// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Where a backup archive waits for its disk when an update is taken back or
// the archive is rewritten, and what is lost without the wait if the disk is
// unplugged or the power fails just then:
//
// - discarding an update, and rolling one back at the next start: the
//   journal can be gone from the disk while the cut is not there yet. The
//   archive then ends in half an update, does not open, and nothing says
//   where to cut it: the whole backup is unreadable.
// - compacting and vacuuming: the new archive can have the old one's name
//   while its data never reached the disk. The old archive is gone, so that
//   is the whole backup again.
//
// The waits of an update that goes through are checked by
// backup_archive_truncation_fuzz_test and
// backup_archive_incremental_update_test. ArchiveUpdater::returnTo() waits
// too and is left out: the journal stands until the commit or the discard,
// and each of those waits for the archive again first.

#include <sqlite3.h>

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/use_cases/compact_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/in_memory_archive_file.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::stick_backup;
using namespace seabass::application;
namespace fs = std::filesystem;

namespace
{

using Steps = std::vector<std::string>;

// An archive or journal in memory that writes down, in one list for both,
// each cut and each wait for the medium.
class WatchedFile : public InMemoryArchiveFile
{
public:
    WatchedFile(std::string name, std::shared_ptr<Steps> steps) : m_name(std::move(name)), m_steps(std::move(steps)) {}
    void truncate(std::uint64_t newSize) override
    {
        InMemoryArchiveFile::truncate(newSize);
        m_steps->push_back(m_name + " cut");
    }
    void barrier() override
    {
        InMemoryArchiveFile::barrier();
        m_steps->push_back(m_name + " waited");
    }

private:
    std::string m_name;
    std::shared_ptr<Steps> m_steps;
};

void expectSteps(const Steps &got, const Steps &wanted, const char *what)
{
    if (got == wanted) {
        return;
    }
    std::cerr << what << ": the steps were";
    for (const std::string &step : got) {
        std::cerr << " [" << step << "]";
    }
    std::cerr << std::endl;
    assert(false && "the archive waits for the medium right after it is cut, and before the journal goes");
}

std::span<const std::byte> bytesOf(const std::string &text)
{
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}

// One update that goes through: `files` replace whatever was listed.
void update(ArchiveFile &archive, ArchiveFile &journal, const std::map<std::string, std::string> &files)
{
    const std::uint64_t priorEocd =
        archive.size() > 0 ? Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset : 0;
    ArchiveUpdater updater(archive, journal, {}, priorEocd, 4096);
    updater.begin();
    BackupManifest manifest;
    manifest.stickIdentifier = "uuid";
    manifest.stickLabel = "BARRIER";
    manifest.createdAtUnix = 1'757'000'000;
    for (const auto &[name, content] : files) {
        const auto done = updater.appendFromMemory(name, 20, bytesOf(content));
        ManifestRow row;
        row.path = name;
        row.size = done.entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done.sha256;
        row.crc32 = done.entry.crc32;
        manifest.rows.push_back(row);
    }
    updater.commit(manifest);
}

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeArchive(const fs::path &path, const InMemoryArchiveFile &archive)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(archive.bytes().data()), static_cast<std::streamsize>(archive.size()));
}

// A database most of whose pages are free, for the vacuum to shrink.
std::string fragmentedDatabase(const fs::path &path)
{
    sqlite3 *db = nullptr;
    int rc = sqlite3_open(seabass::pathToUtf8(path).c_str(), &db);
    assert(rc == SQLITE_OK);
    rc = sqlite3_exec(db,
                      "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);"
                      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)"
                      " INSERT INTO t(payload) SELECT zeroblob(2000) FROM n;"
                      "DELETE FROM t WHERE id > 5;",
                      nullptr, nullptr, nullptr);
    assert(rc == SQLITE_OK);
    (void)rc;
    sqlite3_close(db);
    return readFile(path);
}

// Runs `rewrite` and checks its new archive was on the medium, whole, while
// the old one was still in place.
template<typename Rewrite>
void expectWaitBeforeReplacing(const fs::path &archive, const fs::path &temporary, const char *what, Rewrite rewrite)
{
    const std::string before = readFile(archive);
    std::string onTheMedium;
    int waits = 0;
    archiveBarrierHookForTesting() = [&](const fs::path &file) {
        if (file != temporary) {
            return;
        }
        ++waits;
        assert(readFile(archive) == before && "the old archive is in place until the new one is on the medium");
        onTheMedium = readFile(temporary);
    };
    rewrite();
    archiveBarrierHookForTesting() = nullptr;
    if (waits == 0) {
        std::cerr << what << ": the new archive replaced the old one without waiting for the medium" << std::endl;
        assert(false);
    }
    assert(readFile(archive) != before && "the rewrite replaced the archive");
    assert(readFile(archive) == onTheMedium && "nothing was written to the new archive after the wait");
}

}  // namespace

int main()
{
    // ---- An update taken back: discarded, and by the next start ----
    {
        auto steps = std::make_shared<Steps>();
        WatchedFile archive("archive", steps);
        WatchedFile journal("journal", steps);
        update(archive, journal, {{"a", std::string(3000, 'a')}});
        const std::vector<std::byte> before = archive.bytes();
        const std::uint64_t eocd = Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset;
        const std::string more(5000, 'b');

        {
            ArchiveUpdater updater(archive, journal, {}, eocd, 4096);
            updater.begin();
            updater.appendFromMemory("b", 20, bytesOf(more));
            steps->clear();
            updater.abort();
            expectSteps(*steps, {"archive cut", "archive waited", "journal cut", "journal waited"}, "discarding");
            assert(archive.bytes() == before);
        }
        {
            // The program ends in the middle of an update.
            ArchiveUpdater updater(archive, journal, {}, eocd, 4096);
            updater.begin();
            updater.appendFromMemory("b", 20, bytesOf(more));
        }
        assert(!Zip64Reader::tryOpen(archive) && "half an update hides the archive before it: only the journal helps");
        steps->clear();
        const RecoveryOutcome outcome = recoverOnOpen(archive, journal);
        assert(outcome.action == RecoveryOutcome::Action::RolledBack);
        expectSteps(*steps, {"archive cut", "archive waited", "journal cut", "journal waited"}, "rolling back");
        assert(archive.bytes() == before);
        std::cout << "case 1 (an update taken back is on the medium before its journal goes) OK\n";
    }

    const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_archive_barrier_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // ---- Compacting and vacuuming: the new archive before the old one goes ----
    {
        InMemoryArchiveFile archive;
        InMemoryArchiveFile journal;
        update(archive, journal, {{"a", std::string(50000, 'a')}});
        update(archive, journal, {{"a", std::string(40000, 'b')}});
        const fs::path path = root / "compact.zip";
        writeArchive(path, archive);
        expectWaitBeforeReplacing(path, CompactStickBackup::temporaryPathFor(path), "compacting", [&] {
            CompactStickBackupOptions options;
            options.archivePath = path;
            const CompactionOutcome done = CompactStickBackup::execute(options);
            assert(done.status == CompactionOutcome::Status::Compacted);
        });
        std::cout << "case 2 (a compacted archive is on the medium before it replaces the old one) OK\n";
    }
    {
        InMemoryArchiveFile archive;
        InMemoryArchiveFile journal;
        update(archive, journal, {{"Engine Library/Database2/m.db", fragmentedDatabase(root / "m.db")}});
        const fs::path path = root / "vacuum.zip";
        writeArchive(path, archive);
        expectWaitBeforeReplacing(path, VacuumStickBackup::temporaryPathFor(path), "vacuuming", [&] {
            VacuumStickBackupOptions options;
            options.archivePath = path;
            const VacuumOutcome done = VacuumStickBackup::execute(options);
            if (done.status != VacuumOutcome::Status::Vacuumed) {
                std::cerr << "vacuum: " << done.message << std::endl;
            }
            assert(done.status == VacuumOutcome::Status::Vacuumed && done.databasesVacuumed == 1);
        });
        std::cout << "case 3 (a vacuumed archive is on the medium before it replaces the old one) OK\n";
    }

    fs::remove_all(root);
    std::cout << "All backup_archive_barrier tests passed.\n";
    return 0;
}
