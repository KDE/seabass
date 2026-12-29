// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A backup reading a database's journal does not keep its name from the
// program that writes the database (#515): that one deletes the journal and
// makes it again, and on FAT32 and exFAT it cannot as long as somebody has
// the deleted one open. And what is backed up is one state of the set all
// the same.
//
// The hashes of a set, by which a restore knows its own work, read a journal
// the same way.
//
// What each system shows: Linux, that the journal is closed between two
// reads. Windows, that the name can be had there, and how long a program
// waited for it: with SEABASS_TEST_STICKS_IN naming a folder on a FAT32 or
// exFAT disk (pulled_stick.hpp), as on a stick. On NTFS the name is free at
// once either way, so there it proves nothing, and says so.
//
// Not shown anywhere: how long one short read takes on a slow stick.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sys/inotify.h>
#include <unistd.h>
#endif

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/file_entry_source.hpp"
#include "infrastructure/stick_backup/in_memory_archive_file.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::stick_backup;
namespace fs = std::filesystem;
namespace hashing = seabass::infrastructure::hashing;
using Clock = std::chrono::steady_clock;
using Status = DbSetCapture::Status;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

// After this SQLite gives up, and the program's save fails.
constexpr double SqliteWaitsMs = 1400;
constexpr std::size_t MainBytes = 64 * 1024;
constexpr std::size_t ChunkBytes = 64 * 1024;

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool writeFile(const fs::path &file, const std::string &content)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << content;
    return static_cast<bool>(out.flush());
}

hashing::Sha256Digest hashOf(const std::string &content)
{
    hashing::Sha256 hasher;
    hasher.update(content);
    return hasher.finish();
}

// How a program commits: the journal is deleted, and the next one made under
// the same name. Asks again for as long as SQLite does. The milliseconds the
// name was not to be had, or less than 0 when it never was.
double deleteAndMakeAgain(const fs::path &journal, const std::string &content)
{
    const Clock::time_point start = Clock::now();
    std::error_code ec;
    while (!fs::remove(journal, ec) || ec) {
        if (msSince(start) > SqliteWaitsMs) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    while (!std::ofstream(journal, std::ios::binary | std::ios::app)) {
        if (msSince(start) > SqliteWaitsMs) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double waited = msSince(start);
    writeFile(journal, content);
    return waited;
}

// Whether this process has `file` open. Only Linux says.
bool isOpenHere(const fs::path &file)
{
#if defined(__linux__)
    for (const auto &fd : fs::directory_iterator("/proc/self/fd")) {
        std::error_code ec;
        const fs::path target = fs::read_symlink(fd.path(), ec);
        if (!ec && target.native().starts_with(file.native())) {
            return true;  // with " (deleted)" behind it as well
        }
    }
#else
    (void)file;
#endif
    return false;
}

struct Stick
{
    fs::path root;
    std::string name = "Engine Library/Database2/m.db";
    fs::path db() const { return root / seabass::pathFromUtf8(name); }
    fs::path wal() const { return root / seabass::pathFromUtf8(name + "-wal"); }
    fs::path journal() const { return root / seabass::pathFromUtf8(name + "-journal"); }

    // A main file with SQLite's header and no more: nobody opens it here.
    void begin(const std::string &journalContent) const
    {
        std::string main(MainBytes, 'm');
        main.replace(0, 16, std::string("SQLite format 3\0", 16));
        check(writeFile(db(), main) && writeFile(journal(), journalContent), "a database and its journal");
    }
};

struct Archive
{
    std::shared_ptr<FaultClock> clock = std::make_shared<FaultClock>();
    InMemoryArchiveFile file{clock};
    InMemoryArchiveFile record{clock};
    ArchiveUpdater updater{file, record, std::vector<CentralEntry>{}, 0, ChunkBytes};
    Archive() { updater.begin(); }
};

std::string journalOf(char byte, std::size_t bytes = 1024 * 1024)
{
    return std::string(bytes, byte);
}

// `midJournal` is called at each chunk of the journal, not at its last.
DbSetCapture captureWith(const Stick &stick, Archive &archive, int retries, const std::function<void()> &midJournal)
{
    return captureDbSet(stick.root, stick.name, archive.updater, retries, [&](std::uint64_t bytes) {
        if (bytes > MainBytes && bytes < MainBytes + 1024 * 1024) {
            midJournal();
        }
    });
}

void theJournalIsLetGoOf(const Stick &stick)
{
    stick.begin(journalOf('a'));
    Archive archive;
    int asked = 0;
    int open = 0;
    const DbSetCapture capture = captureWith(stick, archive, 0, [&] {
        ++asked;
        open += isOpenHere(stick.journal()) ? 1 : 0;
    });
    check(capture.status == Status::Captured && capture.entries.size() == 2
              && capture.entries[1].sha256 == hashOf(journalOf('a')),
          "read in pieces, the journal is backed up whole " + capture.detail);
#if defined(__linux__)
    check(asked > 0 && open == 0, "and is closed between two of them (" + std::to_string(asked) + " asked, "
                                      + std::to_string(open) + " open)");
#else
    std::cout << "not shown on this system: whether the journal is closed between two of them\n";
#endif
}

// A journal's size is any number of bytes: the last piece is a short one, or
// there is nothing behind a full one.
void anySizeIsReadWhole(const Stick &stick)
{
    constexpr std::size_t Slice = FileEntrySource::Slice;
    for (const std::size_t bytes : {std::size_t{5}, Slice - 1, Slice, Slice + 1, 4 * Slice + 5}) {
        std::string content(bytes, 'a');
        for (std::size_t i = 0; i < bytes; ++i) {
            content[i] = static_cast<char>(i * 31 + i / Slice);  // no two pieces alike
        }
        stick.begin(content);
        Archive archive;
        const DbSetCapture capture = captureDbSet(stick.root, stick.name, archive.updater, 0);
        const std::optional<DbSetContents> contents = readDbSetContents(stick.db());
        check(capture.status == Status::Captured && capture.entries.size() == 2
                  && capture.entries[1].entry.size == bytes && capture.entries[1].sha256 == hashOf(content)
                  && contents && contents->journal == hashOf(content) && !contents->wal,
              "a journal of " + std::to_string(bytes) + " bytes is read whole " + capture.detail);
    }
}

#if defined(__linux__)
// How often `file` is opened while `work` runs, by anybody; less than 0 when
// the system does not say.
int timesOpened(const fs::path &file, const std::function<void()> &work)
{
    const int events = ::inotify_init1(IN_NONBLOCK);
    // The closes too: two opens in a row would be told as one.
    if (events < 0 || ::inotify_add_watch(events, file.c_str(), IN_OPEN | IN_CLOSE) < 0) {
        if (events >= 0) {
            ::close(events);
        }
        return -1;
    }
    work();
    int opened = 0;
    alignas(inotify_event) char buffer[4096];
    for (ssize_t got = 0; (got = ::read(events, buffer, sizeof buffer)) > 0;) {
        for (ssize_t at = 0; at < got;) {
            const auto *event = reinterpret_cast<const inotify_event *>(buffer + at);
            opened += (event->mask & IN_OPEN) != 0 ? 1 : 0;
            at += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
        }
    }
    ::close(events);
    return opened;
}
#endif

// What a restore, the look after it and the repair of covers read a set with.
void theHashesLetGoOfItToo(const Stick &stick)
{
    const std::string content = journalOf('a', 4 * FileEntrySource::Slice + 5);
    stick.begin(content);
#if defined(__linux__)
    std::optional<hashing::Sha256Digest> hash;
    std::optional<DbSetContents> contents;
    const int byHash = timesOpened(stick.journal(), [&] { hash = hashDbSet(stick.db()); });
    const int byContents = timesOpened(stick.journal(), [&] { contents = readDbSetContents(stick.db()); });
    check(hash && contents && contents->journal == hashOf(content), "the set is hashed");
    check(byHash >= 5 && byContents >= 5, "and its journal taken again for each piece (opened " + std::to_string(byHash)
                                              + " and " + std::to_string(byContents) + " times)");
#else
    std::cout << "not shown on this system: whether the hashes close the journal between two reads\n";
#endif
}

void aWalGrows(const Stick &stick)
{
    std::error_code ec;
    stick.begin(journalOf('a'));
    fs::remove(stick.journal(), ec);
    std::string content = journalOf('w', 1024 * 1024 + 5);
    check(writeFile(stick.wal(), content), "a database and its -wal");
    Archive archive;
    bool grown = false;
    const DbSetCapture capture = captureWith(stick, archive, 1, [&] {
        if (!grown) {
            const std::string more(300 * 1024 + 7, 'x');
            std::ofstream wal(stick.wal(), std::ios::binary | std::ios::app);
            wal << more;
            grown = static_cast<bool>(wal.flush());
            content += more;
        }
    });
    check(grown && capture.status == Status::Captured && capture.entries.size() == 2
              && capture.entries[1].entry.size == content.size() && capture.entries[1].sha256 == hashOf(content)
              && archive.updater.newEntryCount() == 2,
          "a -wal that grows while it is read is backed up as it is after that " + capture.detail);
    fs::remove(stick.wal(), ec);
}

// The journal is another for some of the pieces, and then the first again, to
// the byte. The set is the same before and after, so its fingerprint is too:
// only the second reading can tell.
void swappedAndBack(const Stick &stick)
{
    for (const int retries : {0, 1}) {
        stick.begin(journalOf('a'));
        Archive archive;
        int piece = 0;
        const DbSetCapture capture = captureWith(stick, archive, retries, [&] {
            ++piece;
            if (piece == 4) {
                deleteAndMakeAgain(stick.journal(), journalOf('b'));
            } else if (piece == 8) {
                deleteAndMakeAgain(stick.journal(), journalOf('a'));
            }
        });
        check(piece >= 8, "the journal is another one for a while, and then the first again");
        if (retries == 0) {
            check(capture.status == Status::Unstable && capture.entries.empty() && archive.updater.newEntryCount() == 0,
                  "what was read of both is not in the backup " + capture.detail);
        } else {
            check(capture.status == Status::Captured && capture.entries.size() == 2
                      && capture.entries[1].sha256 == hashOf(journalOf('a')) && archive.updater.newEntryCount() == 2,
                  "and read again, it is the first one, whole " + capture.detail);
        }
    }
}

// Only the journal is made anew. A real commit moves the main file's counter
// as well, which the fingerprint sees: this is the harder case.
void anotherProgramCommitsOnce(const Stick &stick)
{
    stick.begin(journalOf('a'));
    Archive archive;
    double waited = 0;
    bool done = false;
    // The backup waits in here: if it had the journal open, no amount of
    // asking again would help.
    const DbSetCapture capture = captureWith(stick, archive, 3, [&] {
        if (!done) {
            done = true;
            waited = deleteAndMakeAgain(stick.journal(), journalOf('b'));
        }
    });
    check(done && waited >= 0, "a program deletes the journal and makes it again in the middle of a backup: "
                                   + (waited < 0 ? std::string("refused until it gave up") : std::to_string(waited) + " ms"));
    check(capture.status == Status::Captured && capture.entries.size() == 2
              && capture.entries[1].sha256 == hashOf(journalOf('b')) && archive.updater.newEntryCount() == 2,
          "and the backup has the new journal, not half of each " + capture.detail);
}

void anotherProgramNeverStops(const Stick &stick)
{
    stick.begin(journalOf('a'));
    Archive archive;
    char next = 'b';
    int refused = 0;
    int left = 0;
    const DbSetCapture capture = captureWith(stick, archive, 1, [&] {
        if (left-- <= 0) {
            left = 5;  // some chunks of one journal, some of the next
            refused += deleteAndMakeAgain(stick.journal(), journalOf(next++)) < 0 ? 1 : 0;
        }
    });
    check(refused == 0, "nor is it refused where it goes on");
    check(capture.status == Status::Unstable && capture.entries.empty() && archive.updater.newEntryCount() == 0,
          "and a set that never holds still is not in the backup " + capture.detail);
}

void theLastCommit(const Stick &stick)
{
    stick.begin(journalOf('a'));
    Archive archive;
    std::error_code ec;
    const DbSetCapture capture = captureWith(stick, archive, 1, [&] { fs::remove(stick.journal(), ec); });
    check(capture.status == Status::Captured && capture.entries.size() == 1,
          "a journal that goes for good is no read error: the database is read again without it " + capture.detail);
}

// Told, not judged: how long a program waits for the name at worst, beside
// somebody who reads the set without a pause. The machine and its virus
// scanner are in it. `readOnce`: whether it got the set whole.
void howLongItWaits(const Stick &stick, const std::string &readings, const std::function<bool()> &readOnce)
{
    const std::string journal = journalOf('j', 16 * 1024 * 1024);
    stick.begin(journal);
    std::atomic<bool> stop{false};
    double longest = 0;
    int commits = 0;
    int refused = 0;
    std::thread program([&] {
        while (!stop.load()) {
            const double waited = deleteAndMakeAgain(stick.journal(), journal);
            ++commits;
            refused += waited < 0 ? 1 : 0;
            longest = std::max(longest, waited);
        }
    });
    int whole = 0;
    const Clock::time_point start = Clock::now();
    int reads = 0;
    for (; reads < 200 && msSince(start) < 5000; ++reads) {
        whole += readOnce() ? 1 : 0;
    }
    stop.store(true);
    program.join();
    std::cout << "seen: beside " << reads << ' ' << readings << " of a journal of 16 MB (" << whole << " read to the end) it was made "
              << commits << " times; the name was waited for " << longest << " ms at most, and given up " << refused
              << " times (SQLite does after about " << SqliteWaitsMs << " ms)\n";
}

}  // namespace

int main()
{
    const fs::path base = seabass::testing::scratchRoot() / "seabass_backup_lets_go_test";
    seabass::testing::removeWithSticks(base);
    fs::create_directories(base);
    Stick stick{base / "stick"};
    if (const std::string why = seabass::testing::makePullable(stick.root); !why.empty()) {
        std::cout << "FAILED: no stick: " << why << "\n";
        return 1;
    }
    const std::string wrongDisk = seabass::testing::sayWhichDisk(stick.root);
    check(wrongDisk.empty(), "the stick is where it should be " + wrongDisk);
    fs::create_directories(stick.db().parent_path());
#if defined(_WIN32)
    const std::string fileSystem = seabass::testing::diskOf(stick.root).fileSystem;
    std::cout << "file system: " << fileSystem
              << (fileSystem == "NTFS" ? ", where a deleted file's name is free at once: this is no proof for FAT32 and exFAT\n" : "\n");
#endif
    theJournalIsLetGoOf(stick);
    anySizeIsReadWhole(stick);
    theHashesLetGoOfItToo(stick);
    aWalGrows(stick);
    swappedAndBack(stick);
    anotherProgramCommitsOnce(stick);
    anotherProgramNeverStops(stick);
    theLastCommit(stick);
    howLongItWaits(stick, "backups", [&] {
        Archive archive;
        return captureDbSet(stick.root, stick.name, archive.updater, 0).status == Status::Captured;
    });
    howLongItWaits(stick, "hashes", [&] { return hashDbSet(stick.db()).has_value(); });

    seabass::testing::removeWithSticks(base);
    std::cout << (failures == 0 ? "all fine\n" : std::to_string(failures) + " FAILED\n");
    return failures == 0 ? 0 : 1;
}
