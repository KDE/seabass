// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #205: vacuuming a backup compacts the SQLite databases inside it
// (their freelist pages only; every row stays) and reports, per backup,
// how much that would reclaim. The rewrite is the compaction shape: a new
// archive written and verified in full, then renamed over the old one, so
// the old backup stays valid until the new one has proven itself. Files
// that are not databases must come through byte-identical.

#include <sqlite3.h>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "application/use_cases/archive_rewrite.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/archive_vacuum.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/in_memory_archive_file.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_aside_record.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

#include "infrastructure/long_paths.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using namespace seabass::infrastructure::stick_backup;
using seabass::application::CancellationToken;
using seabass::application::VacuumOutcome;
using seabass::application::VacuumPreflight;
using seabass::application::VacuumStickBackup;
using seabass::application::VacuumStickBackupOptions;
using seabass::infrastructure::hashing::Sha256;
namespace fs = std::filesystem;

// archive_rewrite.hpp is included by every rewrite use case, so it must not
// put names into seabass::application for them: a `namespace fs =` alias
// there makes this declaration of an `fs` namespace a compile error.
namespace seabass::application::fs
{
struct NotAnAliasFromAHeader;
}

namespace
{
// From here the database `main` cannot be read, nor replaced, until what is
// returned goes. On Windows another program has it open for itself alone: a
// folder there has a size of 0 and counts as another file. Elsewhere a
// folder takes its place, and stays.
std::shared_ptr<void> makeUnreadable(const fs::path &main)
{
#if defined(_WIN32)
    const HANDLE held = ::CreateFileW(main.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (held == INVALID_HANDLE_VALUE) {
        std::cerr << "makeUnreadable: could not open " << seabass::pathToUtf8(main) << ", error " << ::GetLastError() << "\n";
        std::abort();
    }
    return std::shared_ptr<void>(held, [](void *handle) { ::CloseHandle(handle); });
#else
    fs::remove(main);
    fs::create_directories(main / "in-the-way");
    std::ofstream(main / "in-the-way" / "keep.txt") << "x";
    return {};
#endif
}


void execSql(sqlite3 *db, const char *sql)
{
    char *error = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        std::cerr << "sqlite: " << (error ? error : "?") << " for: " << sql << "\n";
        sqlite3_free(error);
        assert(false);
    }
}

sqlite3 *openDb(const fs::path &path)
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(path).c_str(), &db) == SQLITE_OK);
    return db;
}

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// `mtime` from 1980 on: FAT32 and exFAT hold nothing earlier, and Windows
// refuses to set it there.
void writeFile(const fs::path &p, const std::string &content, std::int64_t mtime)
{
    fs::create_directories(p.parent_path());
    {
        std::ofstream out(p, std::ios::binary);
        out << content;
    }
    fs::last_write_time(p, fromUnixSeconds(mtime));
}

// A stick whose Engine database is fragmented and whose -wal still holds
// one committed row, the way a set looks while the DJ software has it
// open: m.db plus m.db-wal side by side. `deleteSql` chooses which rows of
// the 600 are deleted to make the freelist (and so where the 5 kept rows
// sit in the file).
void makeWalStick(const fs::path &stick, const char *deleteSql = "DELETE FROM t WHERE id > 5;")
{
    const fs::path srcDir = stick.parent_path() / "walsrc";
    fs::create_directories(srcDir);
    const fs::path src = srcDir / "src.db";
    sqlite3 *db = openDb(src);
    execSql(db, "PRAGMA page_size=4096;");
    execSql(db, "PRAGMA journal_mode=WAL;");
    execSql(db, "PRAGMA wal_autocheckpoint=0;");  // the last insert must stay in the log
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    std::string blob(2000, 'x');
    {
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(db, "INSERT INTO t(payload) VALUES(?);", -1, &insert, nullptr) == SQLITE_OK);
        execSql(db, "BEGIN;");
        for (int i = 0; i < 600; ++i) {
            assert(sqlite3_bind_blob(insert, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_STATIC) == SQLITE_OK);
            assert(sqlite3_step(insert) == SQLITE_DONE);
            sqlite3_reset(insert);
        }
        execSql(db, "COMMIT;");
        sqlite3_finalize(insert);
    }
    execSql(db, deleteSql);
    // Fold the deletes into the main file, so its header really claims the
    // freelist pages; the insert below then stays in the -wal.
    execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
    execSql(db, "INSERT INTO t(payload) VALUES('still-in-the-log');");
    const fs::path dbDir = stick / "Engine Library" / "Database2";
    fs::create_directories(dbDir);
    std::error_code ec;
    fs::copy_file(src, dbDir / "m.db", fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::copy_file(fs::path(seabass::pathToUtf8(src) + "-wal"), dbDir / "m.db-wal", fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    sqlite3_close(db);
}

// A database with real freelist pages: 600 rows of 2 KiB, all but 5
// deleted. auto_vacuum stays off (the default), so the deleted pages sit
// on the freelist instead of shrinking the file.
void makeFragmentedDb(const fs::path &path)
{
    sqlite3 *db = openDb(path);
    execSql(db, "PRAGMA journal_mode=DELETE;");
    execSql(db, "PRAGMA page_size=4096;");
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    std::string blob(2000, 'x');
    {
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(db, "INSERT INTO t(payload) VALUES(?);", -1, &insert, nullptr) == SQLITE_OK);
        execSql(db, "BEGIN;");
        for (int i = 0; i < 600; ++i) {
            assert(sqlite3_bind_blob(insert, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_STATIC) == SQLITE_OK);
            assert(sqlite3_step(insert) == SQLITE_DONE);
            sqlite3_reset(insert);
        }
        execSql(db, "COMMIT;");
        sqlite3_finalize(insert);
    }
    execSql(db, "DELETE FROM t WHERE id > 5;");
    sqlite3_close(db);
}

// A database with an empty freelist: nothing for VACUUM to reclaim.
void makeCleanDb(const fs::path &path)
{
    sqlite3 *db = openDb(path);
    execSql(db, "PRAGMA journal_mode=DELETE;");
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    execSql(db, "INSERT INTO t(payload) VALUES('small');");
    execSql(db, "VACUUM;");
    sqlite3_close(db);
}

std::uint32_t freelistCount(const fs::path &path)
{
    sqlite3 *db = openDb(path);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "PRAGMA freelist_count;", -1, &stmt, nullptr) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    std::uint32_t count = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

int rowCount(const fs::path &path)
{
    sqlite3 *db = openDb(path);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM t;", -1, &stmt, nullptr) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    int count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

class FileSource : public EntrySource
{
public:
    explicit FileSource(const fs::path &path) : m_in(path, std::ios::binary) {}
    std::size_t read(std::span<std::byte> out) override
    {
        m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        return static_cast<std::size_t>(m_in.gcount());
    }

private:
    std::ifstream m_in;
};

class StringSource : public EntrySource
{
public:
    explicit StringSource(std::string content) : m_content(std::move(content)) {}
    std::size_t read(std::span<std::byte> out) override
    {
        std::size_t take = std::min(out.size(), m_content.size() - m_pos);
        std::memcpy(out.data(), m_content.data() + m_pos, take);
        m_pos += take;
        return take;
    }

private:
    std::string m_content;
    std::size_t m_pos = 0;
};

// What buildArchive stores as the database set.
struct ArchiveOptions
{
    fs::path mainDb;            // the file stored as m.db
    fs::path walPath;           // empty: a fake -wal header; set: this file as the -wal entry
    bool salvagedDb = false;    // mark the m.db manifest row salvaged (read short off a damaged stick)
    bool unwacuumableDb = false;  // store a header-only fake that has the SQLite magic but will not VACUUM
    bool corruptManifestSha = false;  // record a wrong sha256 for the m.db row
    bool addEmptyDb = false;    // also store a 0-byte empty.db after m.db
    bool corruptWalManifestSha = false;  // record a wrong sha256 for the m.db-wal row
    fs::path secondDb;          // set: also store this file as p.db, a second database set
    std::uint64_t walSalvagedFromSize = 0;  // nonzero: the -wal row is salvaged (read short off a damaged stick)
    std::string mainName = "Engine Library/Database2/m.db";  // the main entry's name
    std::string sidecarSuffix = "-wal";  // the sidecar entry: "-wal", or "-journal" for a rollback journal
    std::size_t trackBytes = 50'000;     // size of Tracks/song.mp3
};

// One generation of an archive holding a database set plus a track, with
// the manifest rows BackupStick writes (the m.db row carries the database
// fingerprint in `extra`).
void buildArchive(ArchiveFile &archive, ArchiveFile &journal, const fs::path &dir, const ArchiveOptions &opts)
{
    const std::string dbName = opts.mainName;
    const std::string walName = dbName + opts.sidecarSuffix;
    const std::string trackName = "Tracks/song.mp3";
    const std::string trackContent(opts.trackBytes, 'm');

    ArchiveUpdater updater(archive, journal, {}, 0, 4096);
    updater.begin();
    BackupManifest manifest;
    manifest.stickIdentifier = "uuid-vacuum";
    manifest.stickLabel = "VACUUMTEST";
    manifest.createdAtUnix = 1'760'000'000;

    updater.appendDirectory("Engine Library/", 20);
    updater.appendDirectory("Engine Library/Database2/", 20);
    updater.appendDirectory("Tracks/", 20);
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Engine Library", 0, 20, {}, "", 0, 0});
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Engine Library/Database2", 0, 20, {}, "", 0, 0});
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Tracks", 0, 20, {}, "", 0, 0});

    {
        std::string dbContent;
        if (opts.unwacuumableDb) {
            // A whole 100-byte SQLite header claiming 100 freelist pages,
            // over a body that is not a database: measuring says there is
            // free space, VACUUM refuses the file.
            dbContent.assign(4096, '\0');
            std::memcpy(dbContent.data(), "SQLite format 3\0", 16);
            dbContent[16] = char(0x10);  // page size 4096, big-endian
            dbContent[17] = char(0x00);
            dbContent[39] = char(100);   // freelist page count, big-endian
        } else {
            dbContent = readFile(opts.mainDb);
        }
        StringSource src(dbContent);
        auto done = updater.appendFile(dbName, 20, src, CancellationToken::none());
        assert(done);
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = dbName;
        row.size = done->entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done->sha256;
        row.crc32 = done->entry.crc32;
        if (!opts.unwacuumableDb) {
            auto fingerprint = fingerprintDbSet(opts.mainDb);
            assert(fingerprint);
            row.extra = fingerprint->toHex();
        }
        if (opts.salvagedDb) {
            row.salvagedFromSize = done->entry.size + 1'000'000;  // the stick's file was bigger than what was read
        }
        if (opts.corruptManifestSha) {
            row.sha256[0] = static_cast<std::uint8_t>(row.sha256[0] ^ 0xff);  // no longer the entry's hash
        }
        manifest.rows.push_back(row);
    }
    if (opts.addEmptyDb) {
        // A 0-byte .db after the fragmented one: probing its "header" reads
        // nothing, and must not leave the previous entry's header behind.
        const std::string emptyName = "Engine Library/Database2/empty.db";
        StringSource src("");
        auto done = updater.appendFile(emptyName, 20, src, CancellationToken::none());
        assert(done);
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = emptyName;
        row.size = done->entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done->sha256;
        row.crc32 = done->entry.crc32;
        manifest.rows.push_back(row);
    }
    if (!opts.secondDb.empty()) {
        const std::string secondName = "Engine Library/Database2/p.db";
        StringSource src(readFile(opts.secondDb));
        auto done = updater.appendFile(secondName, 20, src, CancellationToken::none());
        assert(done);
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = secondName;
        row.size = done->entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done->sha256;
        row.crc32 = done->entry.crc32;
        manifest.rows.push_back(row);
    }
    {
        // A sidecar the backup holds alongside the main file; vacuuming
        // the set makes the main file self-contained, so this entry goes.
        // Its content starts with the WAL magic, not the SQLite one.
        std::string walContent;
        if (!opts.walPath.empty()) {
            walContent = readFile(opts.walPath);
        } else {
            walContent = std::string("\x37\x7f\x06\x82", 4) + std::string(28, '\0');
        }
        StringSource src(walContent);
        auto done = updater.appendFile(walName, 20, src, CancellationToken::none());
        assert(done);
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = walName;
        row.size = done->entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done->sha256;
        row.crc32 = done->entry.crc32;
        row.salvagedFromSize = opts.walSalvagedFromSize;
        if (opts.corruptWalManifestSha) {
            row.sha256[0] = static_cast<std::uint8_t>(row.sha256[0] ^ 0xff);  // no longer the entry's hash
        }
        manifest.rows.push_back(row);
    }
    {
        StringSource src(trackContent);
        auto done = updater.appendFile(trackName, 20, src, CancellationToken::none());
        assert(done);
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = trackName;
        row.size = done->entry.size;
        row.mtimeUnix = 20;
        row.sha256 = done->sha256;
        row.crc32 = done->entry.crc32;
        manifest.rows.push_back(row);
    }
    updater.commit(manifest);
    (void)dir;
}

void dumpArchive(const InMemoryArchiveFile &archive, const fs::path &zipPath)
{
    std::ofstream out(zipPath, std::ios::binary);
    const std::vector<std::byte> &bytes = archive.bytes();
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// A WAL-mode database whose main file carries a real freelist (so
// vacuuming is suggested) and whose -wal holds a large committed blob of
// zeros. Copied while the connection is open, so the blob is still only in
// the log, the way a backup captures a set.
std::pair<fs::path, fs::path> makeWalDbPair(const fs::path &dir)
{
    fs::create_directories(dir);
    const fs::path main = dir / "wal.db";
    sqlite3 *db = openDb(main);
    execSql(db, "PRAGMA page_size=4096;");
    execSql(db, "PRAGMA journal_mode=WAL;");
    execSql(db, "PRAGMA wal_autocheckpoint=0;");  // the blob below must stay in the log
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    std::string blob(2000, 'x');
    {
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(db, "INSERT INTO t(payload) VALUES(?);", -1, &insert, nullptr) == SQLITE_OK);
        execSql(db, "BEGIN;");
        for (int i = 0; i < 600; ++i) {
            assert(sqlite3_bind_blob(insert, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_STATIC) == SQLITE_OK);
            assert(sqlite3_step(insert) == SQLITE_DONE);
            sqlite3_reset(insert);
        }
        execSql(db, "COMMIT;");
        sqlite3_finalize(insert);
    }
    execSql(db, "DELETE FROM t WHERE id > 5;");
    // Fold the deletes into the main file, so its header really claims the
    // freelist pages; the blob below then stays in the -wal.
    execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
    std::string zeros(3u << 20, '\0');
    {
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(db, "INSERT INTO t(payload) VALUES(?);", -1, &insert, nullptr) == SQLITE_OK);
        assert(sqlite3_bind_blob(insert, 1, zeros.data(), static_cast<int>(zeros.size()), SQLITE_STATIC) == SQLITE_OK);
        assert(sqlite3_step(insert) == SQLITE_DONE);
        sqlite3_finalize(insert);
    }
    const fs::path mainCopy = dir / "wal-main.db";
    const fs::path walCopy = dir / "wal-side.db";
    std::error_code ec;
    fs::copy_file(main, mainCopy, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::copy_file(fs::path(seabass::pathToUtf8(main) + "-wal"), walCopy, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    sqlite3_close(db);
    return {mainCopy, walCopy};
}

// The same archive shape as buildArchive, but written with Zip64Writer
// directly so the -wal entry can be deflated (the updater only stores):
// a log of zeros compresses to almost nothing, and folding it into the
// main file during the vacuum makes the archive bigger than it was.
void buildCompressedWalArchive(ArchiveFile &archive, const fs::path &mainDb, const fs::path &wal)
{
    const std::string dbName = "Engine Library/Database2/m.db";
    const std::string walName = dbName + "-wal";
    const std::string trackName = "Tracks/song.mp3";

    BackupManifest manifest;
    manifest.stickIdentifier = "uuid-vacuum";
    manifest.stickLabel = "VACUUMTEST";
    manifest.createdAtUnix = 1'760'000'000;

    Zip64Writer writer(archive, {});
    writer.addDirectory("Engine Library/", 20);
    writer.addDirectory("Engine Library/Database2/", 20);
    writer.addDirectory("Tracks/", 20);
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Engine Library", 0, 20, {}, "", 0, 0});
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Engine Library/Database2", 0, 20, {}, "", 0, 0});
    manifest.rows.push_back(ManifestRow{ManifestRow::Kind::Directory, "Tracks", 0, 20, {}, "", 0, 0});
    auto append = [&](const std::string &name, EntrySource &src, Compression compression) {
        Zip64Writer::EntrySink sink = writer.beginFile(name, 20, compression);
        std::vector<std::byte> chunk(1u << 20);
        for (;;) {
            const std::size_t got = src.read(chunk);
            if (got == 0) {
                break;
            }
            sink.write(std::span<const std::byte>(chunk.data(), got));
        }
        const CentralEntry entry = sink.finish();
        ManifestRow row;
        row.kind = ManifestRow::Kind::File;
        row.path = name;
        row.size = entry.size;
        row.mtimeUnix = 20;
        row.sha256 = sink.sha256();
        row.crc32 = entry.crc32;
        manifest.rows.push_back(row);
    };
    {
        FileSource src(mainDb);
        append(dbName, src, Compression::Store);
    }
    {
        FileSource src(wal);
        append(walName, src, Compression::Deflate);
    }
    {
        StringSource src(std::string(50'000, 'm'));
        append(trackName, src, Compression::Store);
    }
    writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
}

BackupManifest manifestOf(const Zip64Reader &reader)
{
    std::string error;
    auto parsed = BackupManifest::parse(reader.readEntryToString(*reader.findEntry(ManifestEntryName)), &error);
    assert(parsed);
    return *parsed;
}

std::map<std::string, std::string> contents(const ArchiveFile &file)
{
    Zip64Reader reader = Zip64Reader::open(file);
    std::map<std::string, std::string> out;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &e = reader.entries()[i];
        out[e.name] = e.isDirectory ? "<dir>" : reader.readEntryToString(i);
    }
    return out;
}

std::string integrityCheck(const fs::path &path)
{
    sqlite3 *db = openDb(path);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "PRAGMA integrity_check;", -1, &stmt, nullptr) == SQLITE_OK);
    std::string result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (!result.empty()) {
            result += "\n";
        }
        result += text ? reinterpret_cast<const char *>(text) : "";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return result;
}

// Bytes 18 and 19 of a SQLite header: 1 1 rollback journal, 2 2 WAL.
std::pair<int, int> journalModeBytes(const std::string &databaseBytes)
{
    assert(databaseBytes.size() >= 100);
    return {static_cast<unsigned char>(databaseBytes[18]), static_cast<unsigned char>(databaseBytes[19])};
}

// The stick's database written to while the DJ software has it open:
// `sql` runs on a WAL connection that does not checkpoint (on top of the
// stick's own -wal, when it has one), and the main file and its -wal are
// copied onto the stick before the connection closes, so the log stays
// beside the main file there.
void growWal(const fs::path &stickDb, const fs::path &scratch, const char *sql)
{
    fs::create_directories(scratch);
    const fs::path src = scratch / "grow.db";
    std::error_code ec;
    fs::copy_file(stickDb, src, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    const fs::path stickWal(seabass::pathToUtf8(stickDb) + "-wal");
    if (fs::exists(stickWal)) {
        fs::copy_file(stickWal, fs::path(seabass::pathToUtf8(src) + "-wal"), fs::copy_options::overwrite_existing, ec);
        assert(!ec);
    }
    sqlite3 *db = openDb(src);
    execSql(db, "PRAGMA journal_mode=WAL;");
    execSql(db, "PRAGMA wal_autocheckpoint=0;");
    execSql(db, sql);
    fs::copy_file(src, stickDb, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::copy_file(fs::path(seabass::pathToUtf8(src) + "-wal"), fs::path(seabass::pathToUtf8(stickDb) + "-wal"),
                  fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    sqlite3_close(db);
}

// The sidecars a persistent-WAL SQLite (Apple's) leaves beside a database
// after the last connection closes: a 0-byte -wal and the -shm. Removed;
// a -wal with anything in it is left, it is not what this is for.
void removeEmptySidecars(const fs::path &mainDb)
{
    std::error_code ec;
    const fs::path wal = fs::path(seabass::pathToUtf8(mainDb) + "-wal");
    if (fs::exists(wal, ec) && fs::file_size(wal, ec) == 0) {
        fs::remove(wal, ec);
    }
    fs::remove(fs::path(seabass::pathToUtf8(mainDb) + "-shm"), ec);
}

// A stick whose Engine database is in WAL mode and fully checkpointed:
// no -wal beside it when it is backed up.
void makeCheckpointedWalStick(const fs::path &stick)
{
    const fs::path dbDir = stick / "Engine Library" / "Database2";
    fs::create_directories(dbDir);
    sqlite3 *db = openDb(dbDir / "m.db");
    execSql(db, "PRAGMA page_size=4096;");
    execSql(db, "PRAGMA journal_mode=WAL;");
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    execSql(db, "INSERT INTO t(payload) VALUES('one'), ('two'), ('three');");
    sqlite3_close(db);  // the last connection checkpoints the -wal
    // Checkpointed, not always gone: Apple's SQLite keeps the WAL file
    // (persistent WAL, emptied to 0 bytes) and the -shm beside the
    // database after the last connection closes, where SQLite elsewhere
    // removes both. The stick this makes has neither either way; the
    // one with an empty -wal is a case of its own below.
    removeEmptySidecars(dbDir / "m.db");
    assert(!fs::exists(dbDir / "m.db-wal"));
    writeFile(stick / "Tracks" / "song.mp3", std::string(30'000, 't'), 1'700'000'000);
}

seabass::application::BackupStickOptions backupOptionsFor(const fs::path &stick, const fs::path &archive)
{
    seabass::application::BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid-" + seabass::pathToUtf8(archive.stem());
    options.stickLabel = seabass::pathToUtf8(archive.stem());
    options.readLibraryFingerprint = [] { return std::string(); };
    return options;
}

seabass::application::RestoreSummary overlayRestore(const fs::path &archive, const fs::path &target)
{
    seabass::application::RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = target;
    options.exact = false;  // overlay, the default
    options.freeSpaceMarginBytes = 0;
    return seabass::application::RestoreStickBackup::execute(options);
}

seabass::application::RestoreSummary exactRestore(const fs::path &archive, const fs::path &target)
{
    seabass::application::RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = target;
    options.exact = true;
    options.freeSpaceMarginBytes = 0;
    return seabass::application::RestoreStickBackup::execute(options);
}

// A database copied while a write to it was under way in DELETE journal
// mode, the way a stick pulled mid-write leaves Engine's m.db: the main
// file with some of the transaction's pages already in it, and the hot
// -journal that rolls them back. Rolled back, it holds the 5 rows of a
// fragmented database.
std::pair<fs::path, fs::path> makeHotJournalPair(const fs::path &dir)
{
    fs::create_directories(dir);
    const fs::path src = dir / "hot.db";
    makeFragmentedDb(src);
    sqlite3 *db = openDb(src);
    execSql(db, "PRAGMA cache_size=2;");  // spill the transaction's pages into the main file
    execSql(db, "BEGIN;");
    execSql(db, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300) "
                "INSERT INTO t(payload) SELECT randomblob(2000) FROM n;");
    const fs::path mainCopy = dir / "hot-main.db";
    const fs::path journalCopy = dir / "hot-journal.db";
    std::error_code ec;
    fs::copy_file(src, mainCopy, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::copy_file(fs::path(seabass::pathToUtf8(src) + "-journal"), journalCopy, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    execSql(db, "ROLLBACK;");
    sqlite3_close(db);
    assert(fs::file_size(journalCopy) > 512);
    return {mainCopy, journalCopy};
}

// A WAL database of 3 checkpointed rows and 20 commits since, only in its
// -wal: `main` and `main`-wal, copied while the writer was still open.
void makeWalWithCommitsInLog(const fs::path &main)
{
    const fs::path dir = main.parent_path();
    fs::create_directories(dir);
    const fs::path src = dir / "live-src.db";
    sqlite3 *db = openDb(src);
    execSql(db, "PRAGMA journal_mode=WAL;");
    execSql(db, "PRAGMA wal_autocheckpoint=0;");
    execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload BLOB);");
    execSql(db, "INSERT INTO t(payload) VALUES (randomblob(100)), (randomblob(100)), (randomblob(100));");
    execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
    for (int i = 0; i < 20; ++i) {
        execSql(db, "INSERT INTO t(payload) VALUES (randomblob(100));");
    }
    std::error_code ec;
    fs::copy_file(src, main, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::copy_file(fs::path(seabass::pathToUtf8(src) + "-wal"), fs::path(seabass::pathToUtf8(main) + "-wal"),
                  fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    sqlite3_close(db);
    fs::remove(src);
}

// Rows and integrity of the database at `main` with whatever sidecar
// `suffix` is beside it, read from a copy so the files themselves stay.
std::pair<int, std::string> readDbSetCopy(const fs::path &main, const std::string &suffix, const fs::path &scratch)
{
    fs::create_directories(scratch);
    const fs::path copy = scratch / "check.db";
    std::error_code ec;
    fs::remove(copy, ec);
    fs::remove(fs::path(seabass::pathToUtf8(copy) + suffix), ec);
    fs::copy_file(main, copy, ec);
    assert(!ec);
    const fs::path side(seabass::pathToUtf8(main) + suffix);
    if (fs::exists(side)) {
        fs::copy_file(side, fs::path(seabass::pathToUtf8(copy) + suffix), ec);
        assert(!ec);
    }
    const std::string integrity = integrityCheck(copy);
    const int rows = rowCount(copy);
    return {rows, integrity};
}

// What a restore does before moving a log aside: the record of its main.
void writeAsideRecord(const fs::path &main, const fs::path &aside)
{
    const std::string record = seabass::application::restoreAsideMainRecord(main);
    assert(!record.empty());
    std::ofstream out(fs::path(seabass::pathToUtf8(aside) + ".main"), std::ios::binary);
    out << record;
}

// A manifest text in format version `version`, its #sha256 trailer right.
std::string manifestWithVersion(int version)
{
    std::string body = "seabass-stick-manifest\t" + std::to_string(version) + "\tuuid-newer\tNEWER\tcomplete\t1760000000\n";
    return body + "#sha256\t" + seabass::infrastructure::hashing::toHex(Sha256::of(body)) + "\n";
}

std::size_t setFolders(const fs::path &workDir)
{
    std::size_t count = 0;
    for (const auto &entry : fs::directory_iterator(workDir)) {
        if (entry.is_directory() && seabass::pathToUtf8(entry.path().filename()).rfind("set-", 0) == 0) {
            ++count;
        }
    }
    return count;
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_backup_archive_vacuum_test";
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path fragmentedDb = root / "fragmented.db";
    const fs::path cleanDb = root / "clean.db";
    makeFragmentedDb(fragmentedDb);
    makeCleanDb(cleanDb);
    const std::uint32_t freePages = freelistCount(fragmentedDb);
    assert(freePages > 100);  // ~2 MB of freelist: clearly worth vacuuming
    const std::uint64_t dbFreeBytes = std::uint64_t{freePages} * 4096;

    // ---- The header parse: freelist pages times page size ----
    {
        std::string header = readFile(fragmentedDb).substr(0, 100);
        std::vector<std::byte> bytes(header.size());
        std::memcpy(bytes.data(), header.data(), header.size());
        SqliteHeaderStats stats = sqliteHeaderStats(bytes);
        assert(stats.isSqlite);
        assert(stats.pageSize == 4096);
        assert(stats.freelistPages == freePages);
        assert(stats.freeBytes == dbFreeBytes);

        std::string garbage(100, 'z');
        std::vector<std::byte> gbytes(garbage.size());
        std::memcpy(gbytes.data(), garbage.data(), garbage.size());
        assert(!sqliteHeaderStats(gbytes).isSqlite);
        assert(!sqliteHeaderStats({}).isSqlite);  // shorter than a header

        // Page size 1 in the header means 65536.
        std::vector<std::byte> big(bytes);
        big[16] = std::byte{0};
        big[17] = std::byte{1};
        assert(sqliteHeaderStats(big).pageSize == 65536);
        std::cout << "case 1 (SQLite header: magic, page size, freelist bytes) OK\n";
    }

    // ---- What the listing can say about an archive without unpacking it ----
    InMemoryArchiveFile archive;
    InMemoryArchiveFile journal;
    buildArchive(archive, journal, root, ArchiveOptions{fragmentedDb});
    {
        Zip64Reader reader = Zip64Reader::open(archive);
        VacuumSpaceReport report = vacuumableSpace(reader, manifestOf(reader));
        assert(report.archiveBytes == archive.size());
        assert(report.sqliteFreeBytes == dbFreeBytes);
        assert(report.databases.size() == 1);
        assert(report.databases[0].first == "Engine Library/Database2/m.db");
        assert(report.databases[0].second == dbFreeBytes);
        assert(report.reclaimableBytes >= report.sqliteFreeBytes);
        assert(report.suggested);
        std::cout << "case 2 (vacuumableSpace reads headers only and counts freelist bytes) OK\n";
    }

    // ---- The rewrite: databases compacted, everything else byte-identical ----
    {
        Zip64Reader reader = Zip64Reader::open(archive);
        BackupManifest manifest = *BackupManifest::parse(reader.readEntryToString(*reader.findEntry(ManifestEntryName)));
        const std::string oldDbBytes = reader.readEntryToString(*reader.findEntry("Engine Library/Database2/m.db"));
        const std::string oldFingerprint = manifest.findRow("Engine Library/Database2/m.db")->extra;

        fs::path workDir = root / "work";
        InMemoryArchiveFile vacuumed;
        VacuumResult result = vacuumArchive(reader, manifest, vacuumed, workDir);
        assert(!result.cancelled);
        assert(result.databasesVacuumed == 1);
        assert(result.sqliteBytesReclaimed >= dbFreeBytes - 4096);  // a page of slack at most
        assert(result.bytesAfter < result.bytesBefore);
        assert(result.bytesAfter == vacuumed.size());

        Zip64Reader after = Zip64Reader::open(vacuumed);
        // The sidecar is gone; the main file stands alone.
        assert(!after.findEntry("Engine Library/Database2/m.db-wal"));
        assert(after.findEntry("Engine Library/Database2/m.db"));
        assert(after.findEntry("Tracks/song.mp3"));
        // Not a database: byte-identical, which is what a rig or test
        // reference compares.
        assert(after.readEntryToString(*after.findEntry("Tracks/song.mp3")) == std::string(50'000, 'm'));
        // The database shrank and still holds every row.
        const std::string newDbBytes = after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db"));
        assert(newDbBytes.size() < oldDbBytes.size());
        fs::path extracted = root / "check.db";
        { std::ofstream out(extracted, std::ios::binary); out << newDbBytes; }
        assert(rowCount(extracted) == 5);
        assert(freelistCount(extracted) == 0);

        // The manifest describes the new bytes: size, crc32 and sha256 of
        // the vacuumed database, and the stick-side fingerprint kept, so
        // the next incremental backup still sees the library as unchanged.
        BackupManifest newManifest = *BackupManifest::parse(after.readEntryToString(*after.findEntry(ManifestEntryName)));
        const ManifestRow *dbRow = newManifest.findRow("Engine Library/Database2/m.db");
        assert(dbRow);
        const CentralEntry &dbEntry = after.entries()[*after.findEntry("Engine Library/Database2/m.db")];
        assert(dbRow->size == dbEntry.size);
        assert(dbRow->crc32 == dbEntry.crc32);
        Sha256 hash;
        hash.update(std::string_view(newDbBytes));
        assert(dbRow->sha256 == hash.finish());
        assert(dbRow->extra == oldFingerprint);
        // ...and the stick-side stat of the captured database, so the next
        // backup's diff compares the stick against what it still has.
        assert(dbRow->stickSize == oldDbBytes.size());
        assert(dbRow->stickMtimeUnix == 20);
        assert(!newManifest.findRow("Engine Library/Database2/m.db-wal"));
        // ...and the archive verifies against it.
        std::string error;
        assert(verifyArchiveTail(vacuumed, 0, &error));
        fs::remove_all(workDir);
        std::cout << "case 3 (vacuum rewrites databases, keeps other bytes identical, updates the manifest) OK\n";

        CancellationToken token;
        token.cancel();
        InMemoryArchiveFile abandoned;
        assert(vacuumArchive(reader, manifest, abandoned, root / "work2", token).cancelled);
        assert(!Zip64Reader::tryOpen(abandoned).has_value());
        fs::remove_all(root / "work2");
        std::cout << "case 4 (cancelled vacuum yields no usable archive) OK\n";

        // A vacuumed database read back only in part must not be packed as
        // if it were whole: the digest would describe a prefix (#296).
        {
            const fs::path work3 = root / "work3";
            // Only the vacuumed output carries this name; the source the
            // vacuum unpacks is read through SQLite, never this hook.
            seabass::testing::ReadStops stops([](const fs::path &read) -> std::optional<std::size_t> {
                if (read.filename() == "vacuumed.db") {
                    return 4096;
                }
                return std::nullopt;
            });
            InMemoryArchiveFile shortRead;
            bool threw = false;
            try {
                vacuumArchive(reader, manifest, shortRead, work3);
            } catch (const ArchiveFormatError &e) {
                threw = std::string(e.what()).find("could not read the whole") != std::string::npos;
            }
            assert(threw);
            fs::remove_all(work3);
        }
        std::cout << "case 4b (vacuumed database read short is refused) OK\n";
    }

    // ---- The use case on disk: preflight, verified replace, refusal ----
    {
        const fs::path zipPath = root / "VACUUMTEST.zip";
        {
            std::ofstream out(zipPath, std::ios::binary);
            const std::vector<std::byte> &bytes = archive.bytes();
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        const std::string originalBytes = readFile(zipPath);

        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.error.empty());
        assert(pre.archiveBytes == originalBytes.size());
        assert(pre.sqliteFreeBytes == dbFreeBytes);
        assert(pre.reclaimableBytes >= dbFreeBytes);
        assert(pre.suggested);
        assert(pre.enoughFreeSpace);

        // Manage Backups' listing says the same thing per backup.
        auto listed = seabass::application::ManageStickBackups::list(root, "");
        assert(listed.size() == 1);
        assert(listed[0].vacuumReclaimableBytes >= dbFreeBytes);
        assert(listed[0].vacuumSuggested);

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        assert(outcome.databasesVacuumed == 1);
        assert(outcome.bytesBefore == originalBytes.size());
        assert(outcome.bytesAfter < outcome.bytesBefore);
        assert(outcome.reclaimedBytes == outcome.bytesBefore - outcome.bytesAfter);
        // The old archive was replaced only by the verified new one, and
        // the temporary file is gone, as is the working folder beside the
        // archive (a leftover one from a crashed run is removed at start).
        assert(readFile(zipPath).size() == outcome.bytesAfter);
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));

        // The vacuumed backup opens, its database is whole, the track file
        // is untouched, and now nothing is left to reclaim.
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader after = Zip64Reader::open(onDisk);
        std::string error;
        assert(verifyArchiveTail(onDisk, 0, &error));
        fs::path extracted = root / "check2.db";
        { std::ofstream out(extracted, std::ios::binary); out << after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db")); }
        assert(rowCount(extracted) == 5);
        assert(after.readEntryToString(*after.findEntry("Tracks/song.mp3")) == std::string(50'000, 'm'));
        assert(vacuumableSpace(after, manifestOf(after)).reclaimableBytes == 0);
        auto relisted = seabass::application::ManageStickBackups::list(root, "");
        assert(relisted.size() == 1);
        assert(relisted[0].vacuumReclaimableBytes == 0);
        assert(!relisted[0].vacuumSuggested);
        std::cout << "case 5 (preflight and execute on disk; listing reports before and after) OK\n";
    }

    // ---- The new copy's name not confirmed by the drive ----
    {
        const fs::path zipPath = root / "NOTCONFIRMED.zip";
        const std::vector<std::byte> &bytes = archive.bytes();
        const std::string original(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        // The drive does not confirm the new copy's name (#576): it is in
        // place all the same, and what to do is said. A drive that has no such
        // flush is no reason to say anything.
        for (const std::errc answer : {std::errc::io_error, std::errc::invalid_argument, std::errc::operation_not_supported,
                                       std::errc::permission_denied, std::errc::operation_not_permitted}) {
            std::ofstream(zipPath, std::ios::binary | std::ios::trunc) << original;
            int asked = 0;
            seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
                if (folder != seabass::pathToUtf8(root)) {
                    return std::error_code();
                }
                ++asked;
                return std::make_error_code(answer);
            });
            const VacuumOutcome flushed = VacuumStickBackup::execute(options);
            seabass::infrastructure::setDirectorySyncFailureForTests({});
            assert(asked > 0);
            assert(flushed.status == VacuumOutcome::Status::Vacuumed);
            assert(fs::file_size(zipPath) == flushed.bytesAfter && flushed.bytesAfter < flushed.bytesBefore);
            assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
            assert(flushed.message.empty() == (answer != std::errc::io_error));
            assert(answer != std::errc::io_error
                   || (flushed.message.find("The backup is in place") == 0 && flushed.message.find("Verify Backup") != std::string::npos));
        }
        fs::remove(zipPath);
        using seabass::application::newNameNotSureText;
        assert(newNameNotSureText(true, false).find("Eject the drive, plug it in again, then check the backup") != std::string::npos);
        assert(newNameNotSureText(true, true).find("Restart the computer, then check the backup") != std::string::npos);
        assert(newNameNotSureText(true, true).find("Eject") == std::string::npos);
        for (const bool own : {true, false}) {
            assert(newNameNotSureText(false, own).find("Plug it in again, then check the backup") != std::string::npos);
        }
        std::cout << "case 5b (a new name the drive does not confirm: vacuumed, and said) OK\n";
    }

    // ---- Nothing to reclaim: the file is not rewritten ----
    {
        InMemoryArchiveFile cleanArchive;
        InMemoryArchiveFile cleanJournal;
        buildArchive(cleanArchive, cleanJournal, root, ArchiveOptions{cleanDb});
        const fs::path zipPath = root / "CLEAN.zip";
        {
            std::ofstream out(zipPath, std::ios::binary);
            const std::vector<std::byte> &bytes = cleanArchive.bytes();
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        const std::string originalBytes = readFile(zipPath);

        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.error.empty());
        assert(pre.reclaimableBytes == 0);
        assert(!pre.suggested);

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::NothingToReclaim);
        assert(outcome.bytesAfter == outcome.bytesBefore);
        assert(readFile(zipPath) == originalBytes);  // untouched
        std::cout << "case 6 (nothing reclaimable: the archive is left exactly as it was) OK\n";
    }

    // ---- A -wal that makes the vacuumed archive bigger: reclaimedBytes is 0, not wrapped ----
    {
        const fs::path dir = root / "walgrow";
        const auto [mainDb, walDb] = makeWalDbPair(dir);
        assert(fs::file_size(walDb) > (2u << 20));  // the blob really sits in the log
        InMemoryArchiveFile walArchive;
        buildCompressedWalArchive(walArchive, mainDb, walDb);
        const fs::path zipPath = dir / "WALGROW.zip";
        dumpArchive(walArchive, zipPath);
        const std::string originalBytes = readFile(zipPath);

        // The main file's freelist is what suggests vacuuming; the log
        // entry compresses to almost nothing in the old archive.
        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.error.empty());
        assert(pre.suggested);
        assert(pre.sqliteFreeBytes > 0);  // the main file's header claims its freelist

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        assert(outcome.databasesVacuumed == 1);
        // Folding the -wal into the main file grew the archive...
        assert(outcome.bytesAfter > outcome.bytesBefore);
        assert(outcome.bytesAfter == readFile(zipPath).size());
        // ...so nothing was reclaimed: clamped to 0, not wrapped around.
        assert(outcome.reclaimedBytes == 0);
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        // The log's content came through: every row is still there.
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader after = Zip64Reader::open(onDisk);
        assert(!after.findEntry("Engine Library/Database2/m.db-wal"));
        fs::path extracted = dir / "check.db";
        { std::ofstream out(extracted, std::ios::binary); out << after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db")); }
        assert(rowCount(extracted) == 6);  // 5 small rows plus the blob from the log
        std::cout << "case 7 (a -wal that grows the archive: reclaimedBytes clamps to 0 instead of wrapping) OK\n";
    }

    // ---- Free pages only in a salvaged database: not suggested, and execute leaves the file alone ----
    {
        const fs::path dir = root / "salvaged";
        fs::create_directories(dir);
        InMemoryArchiveFile salvagedArchive;
        InMemoryArchiveFile salvagedJournal;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.salvagedDb = true;
        buildArchive(salvagedArchive, salvagedJournal, dir, opts);
        const fs::path zipPath = dir / "SALVAGED.zip";
        dumpArchive(salvagedArchive, zipPath);
        const std::string originalBytes = readFile(zipPath);

        // The report skips salvaged rows, the way the vacuum does, so it
        // does not promise a gain that never comes.
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(onDisk);
        VacuumSpaceReport report = vacuumableSpace(reader, manifestOf(reader));
        assert(report.sqliteFreeBytes == 0);
        assert(report.reclaimableBytes == 0);
        assert(!report.suggested);
        assert(report.databases.empty());

        auto listed = seabass::application::ManageStickBackups::list(dir, "");
        assert(listed.size() == 1);
        assert(listed[0].vacuumReclaimableBytes == 0);
        assert(!listed[0].vacuumSuggested);

        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.error.empty());
        assert(!pre.suggested);

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::NothingToReclaim);
        assert(readFile(zipPath) == originalBytes);  // untouched: only salvaged space was counted
        std::cout << "case 8 (free pages only in a salvaged database: not suggested, file untouched) OK\n";
    }

    // ---- A failed VACUUM: the archive stays, the working folder beside it does not ----
    {
        const fs::path dir = root / "broken";
        fs::create_directories(dir);
        InMemoryArchiveFile brokenArchive;
        InMemoryArchiveFile brokenJournal;
        ArchiveOptions opts;
        opts.unwacuumableDb = true;
        buildArchive(brokenArchive, brokenJournal, dir, opts);
        const fs::path zipPath = dir / "BROKENDB.zip";
        dumpArchive(brokenArchive, zipPath);
        const std::string originalBytes = readFile(zipPath);

        // Measuring the fake header says there is free space, so the run
        // goes ahead and the VACUUM refuses the file.
        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.error.empty());
        assert(pre.suggested);

        // A leftover working folder from a crashed run sits beside the
        // archive; the run removes it at start and cleans up after itself.
        const fs::path workDir = VacuumStickBackup::workingPathFor(zipPath);
        fs::create_directories(workDir);
        { std::ofstream out(workDir / "leftover.db", std::ios::binary); out << "stale"; }
        assert(fs::exists(workDir));

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Failed);
        assert(!outcome.message.empty());
        assert(readFile(zipPath) == originalBytes);  // the old archive is intact
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(workDir));  // gone after the failed VACUUM too
        std::cout << "case 9 (failed VACUUM: archive intact, working folder beside it removed) OK\n";
    }

    // ---- A vacuum is not undone by the next backup ----
    {
        const fs::path dir = root / "roundtrip";
        const fs::path stick = dir / "stick";
        makeWalStick(stick);
        writeFile(stick / "Tracks" / "song.mp3", std::string(30'000, 't'), 1'700'000'000);
        seabass::application::BackupStickOptions options;
        options.stickRoot = stick;
        options.archivePath = dir / "ROUNDTRIP.zip";
        options.stickIdentifier = "uuid-roundtrip";
        options.stickLabel = "ROUNDTRIP";
        options.readLibraryFingerprint = [] { return std::string(); };
        const seabass::application::BackupStickOutcome first = seabass::application::BackupStick::execute(options);
        assert(first.status == seabass::application::BackupOutcomeStatus::Complete);
        assert(first.databaseCaptured);
        const std::uint64_t sizeAfterBackup = fs::file_size(options.archivePath);

        VacuumStickBackupOptions voptions;
        voptions.archivePath = options.archivePath;
        const VacuumOutcome vacuumed = VacuumStickBackup::execute(voptions);
        assert(vacuumed.status == VacuumOutcome::Status::Vacuumed);
        assert(vacuumed.databasesVacuumed == 1);
        const std::uint64_t vacuumedSize = fs::file_size(options.archivePath);
        assert(vacuumedSize < sizeAfterBackup);
        // VACUUM INTO writes a rollback-journal database; the stick's was a
        // WAL one, and the backup must give back that kind of database.
        {
            PosixArchiveFile onDisk(options.archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(onDisk);
            const std::string dbBytes = reader.readEntryToString(*reader.findEntry("Engine Library/Database2/m.db"));
            const auto [writeVersion, readVersion] = journalModeBytes(dbBytes);
            if (writeVersion != 2 || readVersion != 2) {
                std::cerr << "case 10: vacuumed WAL database header bytes 18-19 are " << writeVersion << " "
                          << readVersion << ", expected 2 2\n";
            }
            assert(writeVersion == 2 && readVersion == 2);
        }

        // The next backup must see the stick's database as unchanged: the
        // vacuumed row carries the stick-side stat, and the dropped -wal
        // counts as neither added nor removed.
        const seabass::application::BackupPreview preview = seabass::application::BackupStick::preview(options);
        assert(preview.error.empty());
        assert(preview.databaseChanged == false);
        assert(preview.bytesToRead == 0);
        assert(preview.added == 0);

        const seabass::application::BackupStickOutcome second = seabass::application::BackupStick::execute(options);
        assert(second.status == seabass::application::BackupOutcomeStatus::NothingToDo);
        assert(second.bytesRead == 0);  // no database bytes read again
        assert(fs::file_size(options.archivePath) == vacuumedSize);  // still the vacuumed archive
        std::cout << "case 10 (a vacuum is not undone by the next backup: preview and execute see nothing to do) OK\n";
    }

    // ---- A vacuumed copy that fails its integrity check never replaces the archive ----
    {
        const fs::path dir = root / "integrity";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        buildArchive(archive2, journal2, dir, ArchiveOptions{fragmentedDb});
        const fs::path zipPath = dir / "INTEGRITY.zip";
        dumpArchive(archive2, zipPath);
        const std::string originalBytes = readFile(zipPath);

        // Corrupt the VACUUM INTO output after it is written, before it is
        // verified: the header magic gone, so no integrity check says ok.
        vacuumOutputHookForTesting = [](const fs::path &out) {
            std::fstream f(out, std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(0);
            f.write("XXXXXXXXXXXXXXXX", 16);
        };
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        vacuumOutputHookForTesting = nullptr;
        assert(outcome.status == VacuumOutcome::Status::Failed);
        assert(!outcome.message.empty());
        assert(readFile(zipPath) == originalBytes);  // the old archive is byte-identical
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        std::cout << "case 11 (a vacuumed copy that fails integrity_check leaves the archive byte-identical) OK\n";
    }

    // ---- An extract whose bytes do not match the manifest fails ----
    {
        const fs::path dir = root / "badmanifest";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.corruptManifestSha = true;
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "BADMANIFEST.zip";
        dumpArchive(archive2, zipPath);
        const std::string originalBytes = readFile(zipPath);

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Failed);
        assert(outcome.message.find("manifest hash") != std::string::npos);
        assert(readFile(zipPath) == originalBytes);  // untouched
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        std::cout << "case 12 (an extract that does not match the manifest hash fails, archive untouched) OK\n";
    }

    // ---- A 0-byte .db entry after a fragmented database is neither counted nor vacuumed ----
    {
        const fs::path dir = root / "emptydb";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.addEmptyDb = true;
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "EMPTYDB.zip";
        dumpArchive(archive2, zipPath);

        {
            PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(onDisk);
            VacuumSpaceReport report = vacuumableSpace(reader, manifestOf(reader));
            assert(report.databases.size() == 1);  // only m.db, not the empty one
            assert(report.databases[0].first == "Engine Library/Database2/m.db");
            assert(report.sqliteFreeBytes == dbFreeBytes);
        }

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        assert(outcome.databasesVacuumed == 1);  // the 0-byte entry is not a database main

        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader after = Zip64Reader::open(onDisk);
        auto empty = after.findEntry("Engine Library/Database2/empty.db");
        assert(empty);
        assert(after.entries()[*empty].size == 0);
        assert(after.readEntryToString(*empty).empty());  // byte-identical: nothing
        std::string error;
        assert(verifyArchiveTail(onDisk, 0, &error));
        std::cout << "case 13 (a 0-byte .db entry is neither counted nor vacuumed) OK\n";
    }

    // ---- Restore never leaves the target's old -wal beside the vacuumed database ----
    {
        const fs::path dir = root / "restorewal";
        const fs::path stick = dir / "stick";
        // The 5 kept rows at the end of the file: vacuuming moves them to
        // its start, so the old and the new page layouts differ.
        makeWalStick(stick, "DELETE FROM t WHERE id <= 595;");
        writeFile(stick / "Tracks" / "song.mp3", std::string(30'000, 't'), 1'700'000'000);
        const fs::path zipPath = dir / "RESTOREWAL.zip";
        const auto first = seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath));
        assert(first.status == seabass::application::BackupOutcomeStatus::Complete);
        const int backedUpRows = 6;  // 5 kept rows plus the one still in the -wal
        VacuumStickBackupOptions voptions;
        voptions.archivePath = zipPath;
        assert(VacuumStickBackup::execute(voptions).status == VacuumOutcome::Status::Vacuumed);

        // The stick as it was backed up, -wal still beside its database,
        // and used on since: the log now also holds a page of one of the
        // kept rows where the old file's layout has it, which in the
        // vacuumed file is somewhere else entirely.
        const fs::path target = dir / "target";
        fs::copy(stick, target, fs::copy_options::recursive);
        const fs::path targetDb = target / "Engine Library" / "Database2" / "m.db";
        assert(fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-wal")));
        growWal(targetDb, dir / "grow", "UPDATE t SET payload = randomblob(2000) WHERE id = 597;");
        // A -shm from the old database as well: it indexes the old log.
        writeFile(fs::path(seabass::pathToUtf8(targetDb) + "-shm"), std::string(32768, '\0'), 1'700'000'000);

        const seabass::application::RestoreSummary summary = overlayRestore(zipPath, target);
        assert(summary.status != seabass::application::RestoreSummary::Status::Failed);
        assert(summary.writeErrors.empty());
        const bool walLeft = fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-wal"));
        const bool shmLeft = fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-shm"));
        const std::string integrity = integrityCheck(targetDb);
        const int rows = integrity == "ok" ? rowCount(targetDb) : -1;
        if (walLeft || shmLeft || integrity != "ok" || rows != backedUpRows) {
            std::cerr << "case 14: after an overlay restore of the vacuumed backup: -wal left " << walLeft
                      << ", -shm left " << shmLeft << ", integrity_check: " << integrity.substr(0, 300)
                      << ", rows " << rows << " (backup has " << backedUpRows << ")\n";
        }
        assert(!walLeft && !shmLeft);
        assert(integrity == "ok");
        assert(rows == backedUpRows);
        std::cout << "case 14 (an overlay restore of a vacuumed WAL backup removes the target's old -wal and -shm; "
                     "the database is whole) OK\n";
    }

    // ---- Restore never leaves a -wal the stick grew after its backup beside the restored database ----
    {
        const fs::path dir = root / "restoregrown";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path zipPath = dir / "RESTOREGROWN.zip";
        const auto first = seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath));
        assert(first.status == seabass::application::BackupOutcomeStatus::Complete);
        {
            PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(onDisk);
            assert(!reader.findEntry("Engine Library/Database2/m.db-wal"));  // the backup's set is the main file only
        }
        const int backedUpRows = 3;

        // A copy of the stick that went on being used: 50 rows more, still
        // in a -wal beside the database.
        const fs::path target = dir / "target";
        fs::copy(stick, target, fs::copy_options::recursive);
        const fs::path targetDb = target / "Engine Library" / "Database2" / "m.db";
        growWal(targetDb, dir / "grow",
                "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 50) "
                "INSERT INTO t(payload) SELECT 'later' FROM n;");
        assert(fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-wal")));

        const seabass::application::RestoreSummary summary = overlayRestore(zipPath, target);
        assert(summary.status != seabass::application::RestoreSummary::Status::Failed);
        assert(summary.writeErrors.empty());
        const bool walLeft = fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-wal"));
        const std::string integrity = integrityCheck(targetDb);
        const int rows = integrity == "ok" ? rowCount(targetDb) : -1;
        if (walLeft || integrity != "ok" || rows != backedUpRows) {
            std::cerr << "case 15: after an overlay restore onto a stick that grew a -wal: -wal left " << walLeft
                      << ", integrity_check: " << integrity.substr(0, 300) << ", rows " << rows << " (backup has "
                      << backedUpRows << ")\n";
        }
        assert(!walLeft);
        assert(integrity == "ok");
        assert(rows == backedUpRows);
        std::cout << "case 15 (an overlay restore onto a stick that grew a -wal since the backup removes it; "
                     "the database is the backup's) OK\n";
    }

    // ---- A second vacuum keeps the stick-side stat: the next backup still carries the database ----
    {
        const fs::path dir = root / "revacuum";
        const fs::path stick = dir / "stick";
        makeWalStick(stick);
        writeFile(stick / "Tracks" / "song.mp3", std::string(30'000, 't'), 1'700'000'000);
        const fs::path zipPath = dir / "REVACUUM.zip";
        const auto options = backupOptionsFor(stick, zipPath);
        assert(seabass::application::BackupStick::execute(options).status
               == seabass::application::BackupOutcomeStatus::Complete);
        VacuumStickBackupOptions voptions;
        voptions.archivePath = zipPath;
        assert(VacuumStickBackup::execute(voptions).status == VacuumOutcome::Status::Vacuumed);

        // Dead space: the track changes, the incremental backup appends its
        // new bytes and the old ones stay behind in the archive.
        writeFile(stick / "Tracks" / "song.mp3", std::string(40'000, 'u'), 1'700'000'100);
        const auto incremental = seabass::application::BackupStick::execute(options);
        assert(incremental.status == seabass::application::BackupOutcomeStatus::Complete);
        assert(incremental.bytesRead == 40'000);  // the track only: the database was carried
        VacuumPreflight pre = VacuumStickBackup::preflight(zipPath);
        assert(pre.deadBytes > 0);
        assert(pre.sqliteFreeBytes == 0);

        const VacuumOutcome again = VacuumStickBackup::execute(voptions);
        assert(again.status == VacuumOutcome::Status::Vacuumed);

        const seabass::application::BackupPreview preview = seabass::application::BackupStick::preview(options);
        if (preview.databaseChanged || preview.bytesToRead != 0) {
            std::cerr << "case 16: after a second vacuum the next backup sees databaseChanged="
                      << preview.databaseChanged << " bytesToRead=" << preview.bytesToRead << "\n";
        }
        assert(preview.error.empty());
        assert(preview.databaseChanged == false);
        assert(preview.bytesToRead == 0);
        std::cout << "case 16 (a second vacuum keeps the stick-side stat; the next backup reads nothing) OK\n";
    }

    // ---- A -wal whose bytes do not match its manifest row fails the vacuum ----
    {
        const fs::path dir = root / "badwal";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.corruptWalManifestSha = true;
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "BADWAL.zip";
        dumpArchive(archive2, zipPath);
        const std::string originalBytes = readFile(zipPath);

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        if (outcome.status != VacuumOutcome::Status::Failed) {
            std::cerr << "case 17: a -wal with a wrong manifest hash was vacuumed (status "
                      << static_cast<int>(outcome.status) << ")\n";
        }
        assert(outcome.status == VacuumOutcome::Status::Failed);
        assert(outcome.message.find("manifest hash") != std::string::npos);
        assert(outcome.message.find("m.db-wal") != std::string::npos);
        assert(readFile(zipPath) == originalBytes);  // byte-identical
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        std::cout << "case 17 (a -wal that does not match its manifest hash fails the vacuum, archive byte-identical) OK\n";
    }

    // ---- Only the bytes that were verified are packed ----
    {
        const fs::path dir = root / "changedbeforepack";
        fs::create_directories(dir);
        for (int variant = 0; variant < 2; ++variant) {
            InMemoryArchiveFile archive2;
            InMemoryArchiveFile journal2;
            buildArchive(archive2, journal2, dir, ArchiveOptions{fragmentedDb});
            const fs::path zipPath = dir / (variant == 0 ? "FLIPPED.zip" : "GONE.zip");
            dumpArchive(archive2, zipPath);
            const std::string originalBytes = readFile(zipPath);
            if (variant == 0) {
                // One byte of the verified file changes before it is packed.
                vacuumBeforePackHookForTesting = [](const fs::path &file) {
                    std::fstream f(file, std::ios::binary | std::ios::in | std::ios::out);
                    f.seekg(-1, std::ios::end);
                    const char last = static_cast<char>(f.get());
                    f.seekp(-1, std::ios::end);
                    f.put(static_cast<char>(last ^ 0x5a));
                };
            } else {
                // The verified file is gone before it is packed.
                vacuumBeforePackHookForTesting = [](const fs::path &file) { fs::remove(file); };
            }
            VacuumStickBackupOptions options;
            options.archivePath = zipPath;
            const VacuumOutcome outcome = VacuumStickBackup::execute(options);
            vacuumBeforePackHookForTesting = nullptr;
            if (outcome.status != VacuumOutcome::Status::Failed) {
                std::cerr << "case 18: a vacuumed file " << (variant == 0 ? "changed" : "removed")
                          << " after its check was packed (status " << static_cast<int>(outcome.status) << ")\n";
            }
            assert(outcome.status == VacuumOutcome::Status::Failed);
            assert(readFile(zipPath) == originalBytes);  // byte-identical
            assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
            assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        }
        std::cout << "case 18 (a vacuumed file changed or removed after its check is never packed) OK\n";
    }

    // ---- The working folder holds one database set at a time ----
    {
        const fs::path dir = root / "twosets";
        fs::create_directories(dir);
        const fs::path secondDb = dir / "fragmented2.db";
        makeFragmentedDb(secondDb);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.secondDb = secondDb;
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "TWOSETS.zip";
        dumpArchive(archive2, zipPath);

        // Called once per set, with set-N/vacuumed.db: count the set
        // folders in the working folder at that moment.
        std::vector<std::size_t> foldersSeen;
        vacuumOutputHookForTesting = [&foldersSeen](const fs::path &out) {
            foldersSeen.push_back(setFolders(out.parent_path().parent_path()));
        };
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        vacuumOutputHookForTesting = nullptr;
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        assert(outcome.databasesVacuumed == 2);
        assert(foldersSeen.size() == 2);
        if (foldersSeen[1] != 1) {
            std::cerr << "case 19: while the second set was vacuumed the working folder held " << foldersSeen[1]
                      << " set folders\n";
        }
        assert(foldersSeen[0] == 1);
        assert(foldersSeen[1] == 1);  // the first set's folder went once it was packed
        std::cout << "case 19 (each set's folder is removed once packed: one set in the working folder at a time) OK\n";
    }

    // ---- The listing measures the settled generation of an unfinished update ----
    {
        const fs::path dir = root / "unfinished";
        fs::create_directories(dir);
        const fs::path zipPath = dir / "UNFINISHED.zip";
        dumpArchive(archive, zipPath);  // the fragmented archive from the top
        const std::uint64_t settledSize = archive.size();
        {
            Zip64Reader reader = Zip64Reader::open(archive);
            JournalRecord record;
            record.preLength = settledSize;
            record.preEocdOffset = reader.layout().endOfCentralDirectoryOffset;
            PosixArchiveFile journalFile(journal::journalPathFor(zipPath), PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        {
            // An update that appended and never finished: no end of central
            // directory at the end of the file any more.
            std::ofstream out(zipPath, std::ios::binary | std::ios::app);
            out << std::string(8192, 'q');
        }
        auto listed = seabass::application::ManageStickBackups::list(dir, "");
        assert(listed.size() == 1);
        assert(listed[0].description.error.empty());
        assert(listed[0].description.archiveBytes == settledSize);
        if (listed[0].vacuumReclaimableBytes < dbFreeBytes) {
            std::cerr << "case 20: the listing says " << listed[0].vacuumReclaimableBytes
                      << " bytes reclaimable for a backup whose settled generation has " << dbFreeBytes << "\n";
        }
        assert(listed[0].vacuumReclaimableBytes >= dbFreeBytes);
        assert(listed[0].vacuumSuggested);
        std::cout << "case 20 (the listing's vacuum figure comes from the same settled view as the rest) OK\n";
    }

    // ---- Not enough room: a sentence with sizes a person reads ----
    {
        const fs::path dir = root / "nospace";
        fs::create_directories(dir);
        const fs::path zipPath = dir / "NOSPACE.zip";
        dumpArchive(archive, zipPath);
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        options.freeSpaceMarginBytes = std::uint64_t{1} << 50;  // 1024.0 TiB
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::NotEnoughSpace);
        std::cout << "  NotEnoughSpace message: " << outcome.message << "\n";
        assert(outcome.message.rfind("Vacuuming needs 1024.0 TiB free, ", 0) == 0);
        assert(outcome.message.size() > 11 && outcome.message.compare(outcome.message.size() - 11, 11, " available.") == 0);
        std::cout << "case 21 (NotEnoughSpace is a capitalised sentence with human-readable sizes) OK\n";
    }

    // ---- A set with a salvaged member is never vacuumed, and the restore still protects the stick ----
    {
        const fs::path dir = root / "salvagedwal";
        const fs::path stick = dir / "stick";
        makeWalStick(stick);
        const fs::path stickDb = stick / "Engine Library" / "Database2" / "m.db";
        const fs::path stickWal(seabass::pathToUtf8(stickDb) + "-wal");
        // More commits in the log, so half of it holds some and not others.
        growWal(stickDb, dir / "grow",
                "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 20) "
                "INSERT INTO t(payload) SELECT randomblob(2000) FROM n;");
        const std::string wholeWal = readFile(stickWal);
        assert(wholeWal.size() > 8192);
        // What a backup off a failing stick holds: the main file whole, the
        // -wal only as far as it could be read.
        const fs::path halfWal = dir / "half.wal";
        writeFile(halfWal, wholeWal.substr(0, wholeWal.size() / 2), 1'700'000'000);
        const fs::path secondDb = dir / "fragmented2.db";
        makeFragmentedDb(secondDb);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = stickDb;
        opts.walPath = halfWal;
        opts.walSalvagedFromSize = wholeWal.size();
        opts.secondDb = secondDb;  // something else worth vacuuming, so the run happens
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "SALVAGEDWAL.zip";
        dumpArchive(archive2, zipPath);
        std::string mainBefore;
        std::string walBefore;
        {
            Zip64Reader reader = Zip64Reader::open(archive2);
            mainBefore = reader.readEntryToString(*reader.findEntry("Engine Library/Database2/m.db"));
            walBefore = reader.readEntryToString(*reader.findEntry("Engine Library/Database2/m.db-wal"));
            const VacuumSpaceReport report = vacuumableSpace(reader, manifestOf(reader));
            // m.db has free pages, but its -wal is a part: not counted.
            if (report.databases.size() != 1) {
                std::cerr << "case 22: the report counts " << report.databases.size() << " databases\n";
            }
            assert(report.databases.size() == 1);
            assert(report.databases[0].first == "Engine Library/Database2/p.db");
        }

        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        {
            PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader after = Zip64Reader::open(onDisk);
            const auto walEntry = after.findEntry("Engine Library/Database2/m.db-wal");
            const BackupManifest manifest = manifestOf(after);
            const ManifestRow *walRow = manifest.findRow("Engine Library/Database2/m.db-wal");
            const bool setKept = walEntry && walRow && walRow->salvagedFromSize == wholeWal.size()
                && after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db")) == mainBefore
                && after.readEntryToString(*walEntry) == walBefore;
            if (!setKept) {
                std::cerr << "case 22: the salvaged set was rewritten: -wal entry " << walEntry.has_value()
                          << ", -wal row salvagedFromSize "
                          << (walRow ? std::to_string(walRow->salvagedFromSize) : std::string("(no row)")) << "\n";
            }
            assert(setKept);
            assert(outcome.databasesVacuumed == 1);  // p.db only
        }

        // Restore onto the whole stick: its main file and whole -wal stay.
        const fs::path target = dir / "target";
        fs::copy(stick, target, fs::copy_options::recursive);
        const fs::path targetDb = target / "Engine Library" / "Database2" / "m.db";
        const fs::path targetWal(seabass::pathToUtf8(targetDb) + "-wal");
        const std::string targetMainBefore = readFile(targetDb);
        const seabass::application::RestoreSummary summary = overlayRestore(zipPath, target);
        const bool walThere = fs::exists(targetWal);
        const bool untouched = readFile(targetDb) == targetMainBefore && walThere && readFile(targetWal) == wholeWal;
        if (!untouched) {
            std::cerr << "case 22: restore onto the whole stick: heldBack " << summary.filesHeldBack << " partial "
                      << summary.partial.size() << " wal exists " << walThere << " main unchanged "
                      << (readFile(targetDb) == targetMainBefore) << "\n";
        }
        assert(untouched);
        assert(summary.filesHeldBack >= 1);
        std::cout << "case 22 (a set with a salvaged -wal is not vacuumed; restoring it still keeps the stick's whole copy) OK\n";
    }

    // ---- A restored main file whose rename fails puts the old sidecars back ----
    {
        const fs::path dir = root / "renamefails";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path zipPath = dir / "RENAMEFAILS.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path target = dir / "target";
        fs::copy(stick, target, fs::copy_options::recursive);
        const fs::path targetDb = target / "Engine Library" / "Database2" / "m.db";
        // A folder where the main file goes: the rename onto it fails
        // after the sidecars beside it were moved aside.
        fs::remove(targetDb);
        fs::create_directories(targetDb / "in-the-way");
        writeFile(targetDb / "in-the-way" / "keep.txt", "x", 1'700'000'000);
        const fs::path targetWal(seabass::pathToUtf8(targetDb) + "-wal");
        const fs::path targetShm(seabass::pathToUtf8(targetDb) + "-shm");
        writeFile(targetWal, std::string(4096, 'w'), 1'700'000'000);
        writeFile(targetShm, std::string(32768, 's'), 1'700'000'000);

        const seabass::application::RestoreSummary summary = overlayRestore(zipPath, target);
        const bool walBack = fs::exists(targetWal) && readFile(targetWal) == std::string(4096, 'w');
        const bool shmBack = fs::exists(targetShm) && readFile(targetShm) == std::string(32768, 's');
        std::string errors;
        for (const std::string &e : summary.writeErrors) {
            errors += e + " | ";
        }
        if (!walBack || !shmBack) {
            std::cerr << "case 23: after a failed rename: -wal back " << walBack << ", -shm back " << shmBack
                      << "; errors: " << errors << "\n";
        }
        assert(walBack && shmBack);
        assert(summary.writeErrors.size() == 1);
        assert(errors.find("put back") != std::string::npos);
        assert(!fs::exists(fs::path(seabass::pathToUtf8(targetWal) + ".seabass-restore-aside")));
        std::cout << "  " << errors << "\n";
        std::cout << "case 23 (a main file whose rename fails: the sidecars moved aside are put back, and the error says so) OK\n";
    }

    // ---- The manifest version: 2 only where a row carries the stick-side stat ----
    {
        PosixArchiveFile onDisk(root / "VACUUMTEST.zip", PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(onDisk);  // vacuumed in case 5
        const std::string vacuumedText = reader.readEntryToString(*reader.findEntry(ManifestEntryName));
        const std::string v2 = "seabass-stick-manifest\t2\t";
        const std::string v1 = "seabass-stick-manifest\t1\t";
        if (vacuumedText.rfind(v2, 0) != 0) {
            std::cerr << "case 24: a vacuumed manifest starts " << vacuumedText.substr(0, 26) << "\n";
        }
        assert(vacuumedText.rfind(v2, 0) == 0);
        // A manifest without the stat is still written, and read, as 1.
        Zip64Reader original = Zip64Reader::open(archive);
        const std::string originalText = original.readEntryToString(*original.findEntry(ManifestEntryName));
        assert(originalText.rfind(v1, 0) == 0);
        assert(BackupManifest::parse(originalText).has_value());
        assert(BackupManifest::parse(vacuumedText).has_value());
        // A version-1 manifest with a ten-field row is malformed, and an
        // unknown version is called one.
        // The header rewritten, and the #sha256 trailer recomputed over it,
        // so it is the version that is judged, not the hash.
        auto withVersion = [&](const std::string &header) {
            std::string body = vacuumedText.substr(0, vacuumedText.rfind("#sha256\t"));
            body.replace(0, v2.size(), header);
            return body + "#sha256\t" + seabass::infrastructure::hashing::toHex(Sha256::of(body)) + "\n";
        };
        std::string error;
        assert(BackupManifest::parse(withVersion(v2), &error).has_value());  // the recomputed trailer is right
        assert(!BackupManifest::parse(withVersion(v1), &error).has_value());
        assert(error.find("malformed") != std::string::npos);
        assert(!BackupManifest::parse(withVersion("seabass-stick-manifest\t3\t"), &error).has_value());
        assert(error.find("unsupported manifest version") != std::string::npos);
        std::cout << "case 24 (manifest version 2 where the stick-side stat is written, 1 otherwise; both read) OK\n";
    }

    // ---- An entry named vacuumed.db is vacuumed like any other ----
    {
        const fs::path dir = root / "namedvacuumed";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.mainName = "Engine Library/Database2/vacuumed.db";
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "NAMEDVACUUMED.zip";
        dumpArchive(archive2, zipPath);
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        if (outcome.status != VacuumOutcome::Status::Vacuumed) {
            std::cerr << "case 25: an entry named vacuumed.db: status " << static_cast<int>(outcome.status) << ", "
                      << outcome.message << "\n";
        }
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        assert(outcome.databasesVacuumed == 1);
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader after = Zip64Reader::open(onDisk);
        const fs::path extracted = dir / "check.db";
        writeFile(extracted, after.readEntryToString(*after.findEntry("Engine Library/Database2/vacuumed.db")), 1'700'000'000);
        assert(rowCount(extracted) == 5);
        assert(freelistCount(extracted) == 0);
        std::cout << "case 25 (an entry named vacuumed.db cannot clash with the vacuum's output) OK\n";
    }

    // ---- The vacuum reads its source: the unpacked set is never written ----
    {
        const fs::path dir = root / "readonlysource";
        const auto [mainDb, walDb] = makeWalDbPair(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = mainDb;
        opts.walPath = walDb;
        buildArchive(archive2, journal2, dir, opts);
        const fs::path zipPath = dir / "READONLYSOURCE.zip";
        dumpArchive(archive2, zipPath);
        const std::uint64_t mainSize = fs::file_size(mainDb);
        const std::uint64_t walSize = fs::file_size(walDb);
        std::uint64_t mainAfterClose = 0;
        std::uint64_t walAfterClose = 0;
        vacuumSourceClosedHookForTesting = [&](const fs::path &main) {
            std::error_code ec;
            mainAfterClose = fs::file_size(main, ec);
            walAfterClose = fs::file_size(fs::path(seabass::pathToUtf8(main) + "-wal"), ec);
            if (ec) {
                walAfterClose = 0;
            }
        };
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        vacuumSourceClosedHookForTesting = nullptr;
        assert(outcome.status == VacuumOutcome::Status::Vacuumed);
        if (mainAfterClose != mainSize || walAfterClose != walSize) {
            std::cerr << "case 26: after the vacuum's source closed: main " << mainAfterClose << " bytes (was "
                      << mainSize << "), -wal " << walAfterClose << " bytes (was " << walSize << ")\n";
        }
        assert(mainAfterClose == mainSize);
        assert(walAfterClose == walSize);
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader after = Zip64Reader::open(onDisk);
        const fs::path extracted = dir / "check2.db";
        writeFile(extracted, after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db")), 1'700'000'000);
        assert(rowCount(extracted) == 6);  // the log's row came through
        std::cout << "case 26 (the vacuum's source is opened read-only: closing it checkpoints nothing into the unpacked set) OK\n";
    }

    // ---- A cancel stops the vacuum inside the database it is on ----
    {
        const fs::path dir = root / "cancelinside";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        buildArchive(archive2, journal2, dir, ArchiveOptions{fragmentedDb});
        const fs::path zipPath = dir / "CANCELINSIDE.zip";
        dumpArchive(archive2, zipPath);
        const std::string originalBytes = readFile(zipPath);
        VacuumStickBackupOptions options;
        options.archivePath = zipPath;
        CancellationToken token;
        options.cancel = token;
        bool packed = false;
        vacuumOutputHookForTesting = [token](const fs::path &) mutable { token.cancel(); };
        vacuumBeforePackHookForTesting = [&packed](const fs::path &) { packed = true; };
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        vacuumOutputHookForTesting = nullptr;
        vacuumBeforePackHookForTesting = nullptr;
        if (packed || outcome.status != VacuumOutcome::Status::Cancelled) {
            std::cerr << "case 27: cancelled inside the set: packed " << packed << ", status "
                      << static_cast<int>(outcome.status) << "\n";
        }
        assert(!packed);
        assert(outcome.status == VacuumOutcome::Status::Cancelled);
        assert(readFile(zipPath) == originalBytes);
        assert(!fs::exists(VacuumStickBackup::temporaryPathFor(zipPath)));
        assert(!fs::exists(VacuumStickBackup::workingPathFor(zipPath)));
        std::cout << "case 27 (a cancel stops the vacuum inside the database it is on; the backup is as it was) OK\n";
    }

    // ---- A set with a hot -journal is vacuumed: rolled back first, then compacted ----
    {
        const fs::path dir = root / "hotjournal";
        const auto [mainDb, journalDb] = makeHotJournalPair(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = mainDb;
        opts.walPath = journalDb;
        opts.sidecarSuffix = "-journal";
        buildArchive(archive2, journal2, dir, opts);
        Zip64Reader reader = Zip64Reader::open(archive2);
        InMemoryArchiveFile vacuumed;
        std::string failure;
        VacuumResult result;
        try {
            result = vacuumArchive(reader, manifestOf(reader), vacuumed, dir / "work");
        } catch (const std::exception &e) {
            failure = e.what();
        }
        if (!failure.empty()) {
            std::cerr << "case 28: vacuuming a set with a hot -journal failed: " << failure << "\n";
        }
        assert(failure.empty());
        assert(result.databasesVacuumed == 1);
        Zip64Reader after = Zip64Reader::open(vacuumed);
        assert(!after.findEntry("Engine Library/Database2/m.db-journal"));
        const fs::path extracted = dir / "check.db";
        writeFile(extracted, after.readEntryToString(*after.findEntry("Engine Library/Database2/m.db")), 1'700'000'000);
        assert(integrityCheck(extracted) == "ok");
        assert(rowCount(extracted) == 5);  // the interrupted transaction rolled back
        fs::remove_all(dir / "work");
        std::cout << "case 28 (a set with a hot -journal is rolled back and vacuumed: whole, with the rolled-back rows) OK\n";
    }

    // ---- A backup a newer Seabass wrote is called that, not damaged ----
    {
        const fs::path dir = root / "newer";
        fs::create_directories(dir);
        const fs::path zipPath = dir / "NEWER.zip";
        {
            PosixArchiveFile file(zipPath, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            writer.finish(manifestWithVersion(3), std::string(ManifestEntryName), 1'760'000'000);
        }
        const std::string newer(NewerSeabassBackupMessage);
        const auto description = seabass::application::RestoreStickBackup::describe(zipPath);
        const auto listed = seabass::application::ManageStickBackups::list(dir, "");
        const fs::path stick = dir / "stick";
        writeFile(stick / "Tracks" / "a.mp3", "a", 1'700'000'000);
        auto options = backupOptionsFor(stick, zipPath);
        const auto preview = seabass::application::BackupStick::preview(options);
        const auto outcome = seabass::application::BackupStick::execute(options);
        if (description.error != newer || outcome.message != newer || preview.error != newer) {
            std::cerr << "case 29: a version-3 backup: describe \"" << description.error << "\"; backup \""
                      << outcome.message << "\"; preview \"" << preview.error << "\"\n";
        }
        assert(description.error == newer);
        assert(description.newerVersion);
        assert(listed.size() == 1 && listed[0].description.error == newer && listed[0].description.newerVersion);
        assert(preview.error == newer);
        assert(outcome.message == newer);
        assert(outcome.message.find("Delete") == std::string::npos);
        assert(outcome.message.find("--") == std::string::npos && outcome.message.find("\xE2\x80\x94") == std::string::npos);
        // A damaged manifest is still damage.
        assert(!BackupManifest::parse(manifestWithVersion(1).substr(1)).has_value());
        std::cout << "case 29 (a version-3 backup says a newer Seabass made it: backup, preview, describe, listing) OK\n";
    }

    // ---- A restore removes an aside an earlier, stopped restore left ----
    {
        const fs::path dir = root / "staleaside";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path zipPath = dir / "STALEASIDE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path target = dir / "target";
        fs::copy(stick, target, fs::copy_options::recursive);
        const fs::path targetDb = target / "Engine Library" / "Database2" / "m.db";
        fs::last_write_time(targetDb, fromUnixSeconds(1'700'000'500));  // so the main file is written again
        const fs::path stale(seabass::pathToUtf8(targetDb) + "-wal.seabass-restore-aside");
        writeFile(stale, std::string(4096, 'o'), 1'700'000'000);
        assert(!fs::exists(fs::path(seabass::pathToUtf8(targetDb) + "-wal")));  // no live sidecar
        const auto summary = overlayRestore(zipPath, target);
        assert(summary.writeErrors.empty());
        assert(summary.filesWritten >= 1);
        if (fs::exists(stale)) {
            std::cerr << "case 30: the stale aside is still there after the restore placed m.db ("
                      << summary.warnings.size() << " warnings)\n";
        }
        assert(!fs::exists(stale));
        std::cout << "case 30 (placing a main file removes an aside left by an earlier restore) OK\n";
    }

    // ---- The next backup stores no file a stopped restore left behind ----
    {
        const fs::path dir = root / "leftovers";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        writeFile(stick / "Engine Library" / "Database2" / "m.db-wal.seabass-restore-aside", std::string(4096, 'o'), 1'700'000'000);
        writeFile(stick / "Tracks" / "song.mp3.seabass-restore-tmp", std::string(777, 'x'), 1'700'000'000);
        for (const char *name : {"m.db-wal.seabass-restore-aside.main", "m.db-wal.seabass-restore-aside.2",
                                 "m.db-wal.seabass-restore-aside.2.main", "m.db-wal.seabass-restore-aside.main.tmp-seabass-write"}) {
            writeFile(stick / "Engine Library" / "Database2" / name, "record", 1'700'000'000);
        }
        const fs::path zipPath = dir / "LEFTOVERS.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        PosixArchiveFile onDisk(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(onDisk);
        const bool aside = reader.findEntry("Engine Library/Database2/m.db-wal.seabass-restore-aside").has_value();
        bool temp = reader.findEntry("Tracks/song.mp3.seabass-restore-tmp").has_value();
        for (const CentralEntry &entry : reader.entries()) {
            temp = temp || entry.name.find(".seabass-restore-aside") != std::string::npos;
        }
        if (aside || temp) {
            std::cerr << "case 31: the backup stored the aside " << aside << ", the restore temp " << temp << "\n";
        }
        assert(!aside && !temp);
        assert(reader.findEntry("Tracks/song.mp3"));
        std::cout << "case 31 (a backup leaves out a restore's aside and temp files, as it does -shm) OK\n";
    }

    // ---- A cancel is noticed inside a large non-database entry, and while verifying ----
    {
        const fs::path dir = root / "cancelcopy";
        fs::create_directories(dir);
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        opts.trackBytes = 6u << 20;  // six pieces of 1 MiB
        buildArchive(archive2, journal2, dir, opts);
        Zip64Reader reader = Zip64Reader::open(archive2);
        CancellationToken token;
        bool cancelSent = false;
        int progressAfterCancel = 0;
        const std::uint64_t trackBytes = opts.trackBytes;
        InMemoryArchiveFile vacuumed;
        const VacuumResult result = vacuumArchive(
            reader, manifestOf(reader), vacuumed, dir / "work", token,
            [&](std::uint64_t done, std::uint64_t total) {
                if (cancelSent) {
                    ++progressAfterCancel;
                } else if (done > total - trackBytes) {  // inside the track
                    token.cancel();
                    cancelSent = true;
                }
            });
        if (!result.cancelled || progressAfterCancel != 0) {
            std::cerr << "case 32: cancelled inside the track: cancelled " << result.cancelled << ", "
                      << progressAfterCancel << " pieces copied after the cancel\n";
        }
        assert(cancelSent);
        assert(result.cancelled);
        assert(progressAfterCancel == 0);
        fs::remove_all(dir / "work");

        // verifyArchiveTail stops between entries too.
        CancellationToken stopped;
        stopped.cancel();
        std::string error;
        const bool verified = verifyArchiveTail(archive2, 0, &error, &stopped);
        if (verified) {
            std::cerr << "case 32: verifyArchiveTail ran to its end after a cancel\n";
        }
        assert(!verified && error == "cancelled");
        assert(verifyArchiveTail(archive2, 0, &error));
        std::cout << "case 32 (a cancel stops a large entry's copy between pieces, and the final verification) OK\n";
    }

    // ---- Every restore removes what a stopped restore left, beside unchanged files too ----
    {
        const fs::path dir = root / "leftoversweep";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path zipPath = dir / "SWEEP.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        for (const bool exact : {false, true}) {
            const fs::path target = dir / (exact ? "exact" : "overlay");
            // A target restored from this backup: every file unchanged, so
            // the restore below writes nothing, and only a sweep finds
            // what sits beside those files.
            fs::create_directories(target);
            assert(overlayRestore(zipPath, target).writeErrors.empty());
            const fs::path aside(seabass::pathToUtf8(target / "Engine Library" / "Database2" / "m.db") + "-wal.seabass-restore-aside");
            const fs::path temp(seabass::pathToUtf8(target / "Tracks" / "song.mp3") + ".seabass-restore-tmp");
            writeFile(aside, std::string(4096, 'o'), 1'700'000'000);
            writeFile(fs::path(seabass::pathToUtf8(aside) + ".main"), "record", 1'700'000'000);
            const fs::path orphanRecord(seabass::pathToUtf8(target / "Engine Library" / "Database2" / "m.db")
                                        + "-journal.seabass-restore-aside.main");
            writeFile(orphanRecord, "record", 1'700'000'000);
            const fs::path recordTemp(seabass::pathToUtf8(aside) + ".main.tmp-seabass-write");
            writeFile(recordTemp, "half a record", 1'700'000'000);
            writeFile(temp, std::string(500'000, 'p'), 1'700'000'000);
            const auto summary = exact ? exactRestore(zipPath, target) : overlayRestore(zipPath, target);
            const bool asideThere = fs::exists(aside) || fs::exists(fs::path(seabass::pathToUtf8(aside) + ".main"))
                                    || fs::exists(orphanRecord) || fs::exists(recordTemp);
            const bool tempThere = fs::exists(temp);
            if (asideThere || tempThere) {
                std::cerr << "case 33 (" << (exact ? "exact" : "overlay") << "): status " << int(summary.status)
                          << " written " << summary.filesWritten << " extrasRemoved " << summary.extrasRemoved
                          << " warnings " << summary.warnings.size() << "; stale aside still there " << asideThere
                          << ", stale tmp still there " << tempThere << "\n";
            }
            assert(summary.status == seabass::application::RestoreSummary::Status::Restored);
            assert(summary.writeErrors.empty() && summary.warnings.empty());
            assert(summary.filesWritten == 0);
            assert(!asideThere && !tempThere);
            assert(fs::exists(target / "Tracks" / "song.mp3"));
        }
        std::cout << "case 33 (overlay and exact restores remove a stale aside beside an unchanged main and a stale tmp) OK\n";
    }

    // ---- A cancel stops the integrity check of the vacuumed copy itself ----
    {
        const fs::path dir = root / "cancelverify";
        fs::create_directories(dir);
        // Indexed rows, so the integrity check has work enough to reach
        // the progress callback; fragmented, so it is vacuumed at all.
        const fs::path indexedDb = dir / "indexed.db";
        {
            sqlite3 *db = openDb(indexedDb);
            execSql(db, "PRAGMA journal_mode=DELETE;");
            execSql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT, payload BLOB);");
            execSql(db, "CREATE INDEX t_k ON t(k);");
            execSql(db, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 20000) "
                        "INSERT INTO t(k, payload) SELECT hex(randomblob(8)), randomblob(100) FROM n;");
            execSql(db, "DELETE FROM t WHERE id % 2 = 0;");
            sqlite3_close(db);
        }
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        ArchiveOptions opts;
        opts.mainDb = indexedDb;
        buildArchive(archive2, journal2, dir, opts);
        Zip64Reader reader = Zip64Reader::open(archive2);
        CancellationToken token;
        bool integrityAnswered = false;
        vacuumVerifyHookForTesting = [&](const fs::path &) { token.cancel(); };
        vacuumIntegrityCheckedHookForTesting = [&](const fs::path &) { integrityAnswered = true; };
        InMemoryArchiveFile vacuumed;
        VacuumResult result;
        std::string failure;
        try {
            result = vacuumArchive(reader, manifestOf(reader), vacuumed, dir / "work", token);
        } catch (const std::exception &e) {
            failure = e.what();
        }
        vacuumVerifyHookForTesting = nullptr;
        vacuumIntegrityCheckedHookForTesting = nullptr;
        if (!result.cancelled || integrityAnswered) {
            std::cerr << "case 34: cancelled as the check began: cancelled " << result.cancelled
                      << ", the integrity check ran to its answer " << integrityAnswered << " " << failure << "\n";
        }
        assert(failure.empty());
        assert(result.cancelled);
        assert(!integrityAnswered);
        fs::remove_all(dir / "work");
        std::cout << "case 34 (a cancel interrupts the vacuumed copy's integrity check) OK\n";
    }

    // ---- Recovery never truncates an archive a newer Seabass wrote ----
    {
        const fs::path dir = root / "newerrecovery";
        fs::create_directories(dir);
        auto writeNewer = [](ArchiveFile &file) {
            Zip64Writer writer(file, {});
            const std::string track(200'000, 'n');
            writer.addFileFromMemory("Tracks/new.mp3", 1'760'000'000,
                                     std::span<const std::byte>(reinterpret_cast<const std::byte *>(track.data()), track.size()));
            writer.finish(manifestWithVersion(3), std::string(ManifestEntryName), 1'760'000'000);
        };
        // At the archive level: a journal this Seabass reads as an
        // unfinished first backup, over a newer Seabass's whole archive.
        InMemoryArchiveFile archive2;
        InMemoryArchiveFile journal2;
        writeNewer(archive2);
        journal::write(journal2, JournalRecord{0, 0});
        const std::uint64_t before = archive2.size();
        const RecoveryOutcome outcome = recoverOnOpen(archive2, journal2);
        if (archive2.size() != before) {
            std::cerr << "case 35: recovery truncated a version-3 archive from " << before << " to " << archive2.size() << "\n";
        }
        assert(archive2.size() == before);
        assert(outcome.action == RecoveryOutcome::Action::RefusedNewerVersion);
        assert(journal::read(journal2).kind == JournalState::Kind::Valid);  // left for the Seabass that wrote it

        // Through a backup run: refused with the newer-Seabass message,
        // archive and journal byte-identical.
        const fs::path zipPath = dir / "NEWER.zip";
        {
            PosixArchiveFile file(zipPath, PosixArchiveFile::OpenMode::ReadWrite);
            writeNewer(file);
            PosixArchiveFile journalFile(seabass::application::BackupStick::journalPathFor(zipPath),
                                         PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{0, 0});
        }
        const std::string zipBefore = readFile(zipPath);
        const std::string journalBefore = readFile(seabass::application::BackupStick::journalPathFor(zipPath));
        const fs::path stick = dir / "stick";
        writeFile(stick / "Tracks" / "a.mp3", "a", 1'700'000'000);
        const auto backup = seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath));
        const bool same = fs::exists(zipPath) && readFile(zipPath) == zipBefore
                          && readFile(seabass::application::BackupStick::journalPathFor(zipPath)) == journalBefore;
        if (!same || backup.message != std::string(NewerSeabassBackupMessage)) {
            std::cerr << "case 35: backup into it: \"" << backup.message << "\", archive and journal byte-identical " << same << "\n";
        }
        assert(same);
        assert(backup.message == std::string(NewerSeabassBackupMessage));
        std::cout << "case 35 (recovery leaves a newer Seabass's archive and journal byte-identical, and says why) OK\n";
    }

    // ---- A log moved aside by a stopped restore is put back, never deleted, by a restore that does not place its database ----
    {
        const fs::path dir = root / "logaside";
        // A backup of another stick: it holds no m.db.
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);

        // P12: a restore stopped between moving m.db-wal aside and placing
        // m.db. The log holds 20 commits made since the last checkpoint.
        {
            const fs::path target = dir / "wal";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            assert(readDbSetCopy(main, "-wal", dir / "check").first == 23);
            writeAsideRecord(main, aside);
            fs::rename(wal, aside);
            assert(readDbSetCopy(main, "-wal", dir / "check").first == 3);
            const auto summary = overlayRestore(otherZip, target);
            const bool asideThere = fs::exists(aside);
            const bool walBack = fs::exists(wal);
            const auto [rows, integrity] = readDbSetCopy(main, "-wal", dir / "check");
            bool warned = false;
            for (const std::string &w : summary.warnings) {
                warned = warned || w.find("m.db-wal was put back") != std::string::npos;
            }
            if (rows != 23 || !walBack || asideThere || !warned) {
                std::cerr << "case 36 (-wal): written " << summary.filesWritten << " warnings " << summary.warnings.size()
                          << " rows " << rows << " -wal back " << walBack << " aside still there " << asideThere << "\n";
            }
            assert(summary.writeErrors.empty());
            assert(walBack && !asideThere);
            assert(rows == 23 && integrity == "ok");
            assert(warned);
        }

        // The same with a hot -journal: the only way to roll the torn main
        // file back.
        {
            const fs::path target = dir / "journal";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            fs::create_directories(main.parent_path());
            const auto [tornMain, hotJournal] = makeHotJournalPair(dir / "hot");
            fs::copy_file(tornMain, main);
            const fs::path journalPath(seabass::pathToUtf8(main) + "-journal");
            const fs::path aside(seabass::pathToUtf8(journalPath) + ".seabass-restore-aside");
            writeAsideRecord(main, aside);
            fs::copy_file(hotJournal, aside);
            const auto summary = overlayRestore(otherZip, target);
            const bool asideThere = fs::exists(aside);
            const bool journalBack = fs::exists(journalPath);
            const auto [rows, integrity] = readDbSetCopy(main, "-journal", dir / "check");
            if (rows != 5 || integrity != "ok" || !journalBack || asideThere) {
                std::cerr << "case 36 (-journal): rows " << rows << " integrity " << integrity << " -journal back "
                          << journalBack << " aside still there " << asideThere << "\n";
            }
            assert(journalBack && !asideThere);
            assert(!fs::exists(fs::path(seabass::pathToUtf8(aside) + ".main")));
            assert(rows == 5 && integrity == "ok");
        }
        // An exact restore of that backup removes m.db as an extra, and
        // the aside with it: no log is left without its database.
        {
            const fs::path target = dir / "exact";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            writeAsideRecord(main, aside);
            fs::rename(wal, aside);
            const auto summary = exactRestore(otherZip, target);
            if (fs::exists(main) || fs::exists(wal) || fs::exists(aside)) {
                std::cerr << "case 36 (exact): m.db " << fs::exists(main) << " -wal " << fs::exists(wal) << " aside "
                          << fs::exists(aside) << "\n";
            }
            assert(summary.writeErrors.empty());
            assert(!fs::exists(main) && !fs::exists(wal) && !fs::exists(aside));
            assert(!fs::exists(fs::path(seabass::pathToUtf8(aside) + ".main")));
        }
        std::cout << "case 36 (a restore that does not place the database puts a stopped restore's -wal or -journal back) OK\n";

        // Beside a live log of the same name the aside is kept, and said.
        {
            const fs::path target = dir / "both";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            fs::copy_file(wal, aside);
            const std::string walBefore = readFile(wal);
            const auto summary = overlayRestore(otherZip, target);
            bool warned = false;
            for (const std::string &w : summary.warnings) {
                warned = warned || (w.find("m.db-wal.seabass-restore-aside was kept") != std::string::npos
                                    && w.find("Engine Library/Database2/m.db-wal is there") != std::string::npos);
            }
            if (!fs::exists(aside) || !warned) {
                std::cerr << "case 37: aside still there " << fs::exists(aside) << ", warned " << warned << "\n";
            }
            assert(fs::exists(aside) && readFile(wal) == walBefore);
            assert(warned);

            // A restore of the backup it was being restored from places m.db
            // all the same: the live log goes under a second aside name,
            // and once m.db is placed both asides and their records go.
            const fs::path mine = dir / "mine";
            makeCheckpointedWalStick(mine);
            const fs::path mineZip = dir / "MINE.zip";
            assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
                   == seabass::application::BackupOutcomeStatus::Complete);
            const int backupRows = readDbSetCopy(mine / "Engine Library" / "Database2" / "m.db", "-wal", dir / "check").first;
            writeAsideRecord(main, aside);  // as the restore that stopped wrote it
            const auto placing = overlayRestore(mineZip, target);
            const auto [rows, integrity] = readDbSetCopy(main, "-wal", dir / "check");
            std::size_t leftBeside = 0;
            for (const auto &entry : fs::directory_iterator(main.parent_path())) {
                leftBeside += seabass::pathToUtf8(entry.path().filename()).find(".seabass-restore-aside") != std::string::npos;
            }
            if (!placing.writeErrors.empty() || rows != backupRows || leftBeside != 0) {
                std::cerr << "case 37 (placing): errors " << placing.writeErrors.size() << " rows " << rows << " (backup "
                          << backupRows << ") asides or records left " << leftBeside
                          << (placing.writeErrors.empty() ? "" : ": " + placing.writeErrors[0]) << "\n";
            }
            assert(placing.writeErrors.empty());
            assert(rows == backupRows && integrity == "ok");
            assert(leftBeside == 0);
        }
        std::cout << "case 37 (an aside beside a live log is kept by a restore that does not place it, and does not stop one that does) OK\n";
    }

    // ---- A log is never put back beside a main file it was not moved from ----
    {
        const fs::path dir = root / "notitsmain";
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);

        // A restore that stopped after placing A's main file and before
        // removing the old log it had moved aside, with that log's record.
        {
            const fs::path target = dir / "placed";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            writeAsideRecord(main, aside);
            fs::rename(wal, aside);
            makeFragmentedDb(dir / "a-main.db");  // A's main file, placed
            fs::copy_file(dir / "a-main.db", main, fs::copy_options::overwrite_existing);
            const std::string mainBefore = readFile(main);
            const auto summary = overlayRestore(otherZip, target);
            bool warned = false;
            for (const std::string &w : summary.warnings) {
                warned = warned || (w.find("m.db-wal.seabass-restore-aside was kept") != std::string::npos
                                    && w.find("changes of an older database") != std::string::npos);
            }
            const bool walThere = fs::exists(wal);
            const bool asideThere = fs::exists(aside);
            const bool mainSame = readFile(main) == mainBefore;
            const auto [rows, integrity] = readDbSetCopy(main, "-wal", dir / "check");
            if (walThere || !asideThere || !mainSame || !warned || integrity != "ok") {
                std::cerr << "case 38 (placed): -wal beside A's main " << walThere << ", aside kept " << asideThere
                          << ", m.db unchanged " << mainSame << ", warned " << warned << ", integrity " << integrity
                          << ", rows " << rows << "\n";
            }
            assert(!walThere && asideThere && fs::exists(fs::path(seabass::pathToUtf8(aside) + ".main")));
            assert(mainSame && integrity == "ok" && rows == 5);
            assert(warned);
        }

        // An aside with no record: nothing says which main it belongs to.
        {
            const fs::path target = dir / "norecord";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            fs::rename(wal, aside);
            const auto summary = overlayRestore(otherZip, target);
            bool warned = false;
            for (const std::string &w : summary.warnings) {
                warned = warned || (w.find("m.db-wal.seabass-restore-aside was kept") != std::string::npos
                                    && w.find("it has no record of its database") != std::string::npos);
            }
            if (fs::exists(wal) || !fs::exists(aside) || !warned) {
                std::cerr << "case 38 (no record): -wal " << fs::exists(wal) << ", aside kept " << fs::exists(aside)
                          << ", warned " << warned << "\n";
            }
            assert(!fs::exists(wal) && fs::exists(aside) && warned);
        }
        // A real restore pulled between moving m.db-wal aside and placing
        // m.db: the copy taken at that moment gets its log back, all 23
        // rows, because the restore recorded the main file first.
        {
            const fs::path target = dir / "pulled";
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path mine = dir / "mine";
            makeCheckpointedWalStick(mine);
            const fs::path mineZip = dir / "MINE.zip";
            assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
                   == seabass::application::BackupOutcomeStatus::Complete);
            const fs::path pulled = dir / "pulled-copy";
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &) {
                fs::copy(target, pulled, fs::copy_options::recursive);
                // A pulled stick keeps its files' times; a copy does not.
                for (const auto &entry : fs::recursive_directory_iterator(target)) {
                    if (entry.is_regular_file()) {
                        fs::last_write_time(pulled / entry.path().lexically_relative(target),
                                            fs::last_write_time(entry.path()));
                    }
                }
            };
            const auto placing = overlayRestore(mineZip, target);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            assert(placing.writeErrors.empty());
            const fs::path pulledMain = pulled / "Engine Library" / "Database2" / "m.db";
            const fs::path pulledWal(seabass::pathToUtf8(pulledMain) + "-wal");
            assert(!fs::exists(pulledWal) && fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside")));
            const bool recorded = fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside.main"));
            overlayRestore(otherZip, pulled);
            const auto [rows, integrity] = readDbSetCopy(pulledMain, "-wal", dir / "check");
            if (!recorded || rows != 23) {
                std::cerr << "case 38 (pulled): record written before the move " << recorded << ", rows after " << rows << "\n";
            }
            assert(recorded && rows == 23 && integrity == "ok");
            assert(!fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside.main")));
        }
        std::cout << "case 38 (a log aside goes back only beside the main file its record names; otherwise kept and named) OK\n";
    }

    // ---- The record names the whole main file, not its header ----
    {
        const fs::path dir = root / "wholemain";
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path target = dir / "target";
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        makeWalWithCommitsInLog(main);
        const fs::path wal(seabass::pathToUtf8(main) + "-wal");
        const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
        writeAsideRecord(main, aside);
        fs::rename(wal, aside);
        // Another database in its place: the same size, header and time
        // (WAL mode leaves page 1 alone on a commit; FAT keeps 2 seconds),
        // other pages.
        const std::string before = readFile(main);
        const auto mtime = fs::last_write_time(main);
        {
            sqlite3 *db = openDb(main);
            execSql(db, "UPDATE t SET payload = randomblob(100) WHERE id = 2;");
            execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
            sqlite3_close(db);
        }
        fs::last_write_time(main, mtime);
        removeEmptySidecars(main);  // Apple's SQLite keeps an empty -wal after the close
        const std::string after = readFile(main);
        assert(after.size() == before.size() && after.compare(0, 4096, before, 0, 4096) == 0 && after != before);
        assert(!fs::exists(wal));
        const auto summary = overlayRestore(otherZip, target);
        const bool walThere = fs::exists(wal);
        const bool asideThere = fs::exists(aside);
        if (walThere || !asideThere) {
            std::cerr << "case 39: a main file with the recorded header, size and time but other pages: -wal put back "
                      << walThere << ", aside kept " << asideThere << "\n";
        }
        assert(!walThere && asideThere);
        assert(integrityCheck(main) == "ok");
        std::cout << "case 39 (a log goes back only beside the very main file it was moved from, not one with its header) OK\n";
    }

    // ---- Exact: a log goes with its main file only once that is really removed ----
    {
        const fs::path dir = root / "exactorder";
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        // An extra the exact restore cannot remove: here a folder named
        // m.db that still holds a file no restore removes. Beside it, a
        // log moved aside from it.
        const fs::path target = dir / "target";
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        writeFile(main / "x.seabass-restore-aside", "not a log", 1'700'000'000);
        const fs::path aside(seabass::pathToUtf8(main) + "-wal.seabass-restore-aside");
        writeFile(aside, std::string(4096, 'w'), 1'700'000'000);
        const auto summary = exactRestore(otherZip, target);
        bool warned = false;
        for (const std::string &w : summary.warnings) {
            warned = warned || w.find("m.db-wal.seabass-restore-aside was kept, as") != std::string::npos;
        }
        if (!fs::exists(main) || !fs::exists(aside) || !warned) {
            std::cerr << "case 40: m.db not removable: still there " << fs::exists(main) << ", its log aside kept "
                      << fs::exists(aside) << ", warned " << warned << "\n";
        }
        assert(fs::exists(main) && fs::exists(aside) && warned);
        std::cout << "case 40 (an exact restore keeps a log aside when its main file could not be removed) OK\n";
    }

    // ---- A stick pulled while a live log sat beside one a stopped restore left ----
    {
        const fs::path dir = root / "secondaside";
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);

        const fs::path target = dir / "target";
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        makeWalWithCommitsInLog(main);
        const fs::path wal(seabass::pathToUtf8(main) + "-wal");
        const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
        // The stopped restore's aside: an older log of this same main.
        writeFile(aside, std::string(4096, 'w'), 1'700'000'000);
        writeAsideRecord(main, aside);
        const std::string liveWal = readFile(wal);
        const fs::path pulled = dir / "pulled";
        seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &) {
            fs::copy(target, pulled, fs::copy_options::recursive);
            for (const auto &entry : fs::recursive_directory_iterator(target)) {
                if (entry.is_regular_file()) {
                    fs::last_write_time(pulled / entry.path().lexically_relative(target), fs::last_write_time(entry.path()));
                }
            }
        };
        const auto placing = overlayRestore(mineZip, target);
        seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
        assert(placing.writeErrors.empty());
        const fs::path pulledMain = pulled / "Engine Library" / "Database2" / "m.db";
        const fs::path pulledWal(seabass::pathToUtf8(pulledMain) + "-wal");
        const fs::path pulledAside(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside");
        assert(fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside.2")));
        assert(fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside.2.main")));
        const auto sweep = overlayRestore(otherZip, pulled);
        const bool liveBack = fs::exists(pulledWal) && readFile(pulledWal) == liveWal;
        const auto [rows, integrity] = readDbSetCopy(pulledMain, "-wal", dir / "check");
        if (!liveBack || rows != 23 || !fs::exists(pulledAside)) {
            std::cerr << "case 41: the live log back " << liveBack << ", rows " << rows << ", the older aside kept "
                      << fs::exists(pulledAside) << "\n";
        }
        assert(liveBack && rows == 23 && integrity == "ok");
        assert(fs::exists(pulledAside));  // the older one stays, named
        assert(!fs::exists(fs::path(seabass::pathToUtf8(pulledWal) + ".seabass-restore-aside.2")));
        assert(!sweep.warnings.empty());
        std::cout << "case 41 (pulled with two asides: the live log, the newer, comes back; the older stays) OK\n";
    }

    // ---- P14: placing fails beside a live log and a stale aside ----
    {
        const fs::path dir = root / "p14";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path zipPath = dir / "P14.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(stick, zipPath)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path target = dir / "target";
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        // A folder where the main file goes, as in case 23: the rename fails.
        writeFile(main / "in-the-way" / "keep.txt", "x", 1'700'000'000);
        const fs::path wal(seabass::pathToUtf8(main) + "-wal");
        const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
        const fs::path second(seabass::pathToUtf8(wal) + ".seabass-restore-aside.2");
        writeFile(wal, std::string(5000, 'L'), 1'700'000'000);
        writeFile(aside, std::string(6000, 'S'), 1'700'000'000);
        const auto summary = overlayRestore(zipPath, target);
        std::string errors;
        for (const std::string &e : summary.writeErrors) {
            errors += e + " | ";
        }
        const bool liveBack = fs::exists(wal) && readFile(wal) == std::string(5000, 'L');
        const bool staleKept = fs::exists(aside) && readFile(aside) == std::string(6000, 'S');
        const bool secondLeft = fs::exists(second) || fs::exists(fs::path(seabass::pathToUtf8(second) + ".main"));
        const bool named = errors.find("m.db-wal beside it put back") != std::string::npos
                           && errors.find("kept aside") != std::string::npos
                           && errors.find("m.db-wal.seabass-restore-aside") != std::string::npos;
        if (!liveBack || !staleKept || secondLeft || !named) {
            std::cerr << "case 42: live wal back " << liveBack << " stale aside kept " << staleKept << " .2 or its record left "
                      << secondLeft << "; errors: " << errors << "\n";
        }
        assert(summary.writeErrors.size() == 1);
        assert(liveBack && staleKept && !secondLeft && named);
        std::cout << "case 42 (P14: placing fails; the live log is back as it was, the stale aside kept, the error names both) OK\n";
    }

    // ---- A lone second aside beside a live log: moved to the first name, the live log takes the second ----
    {
        const fs::path dir = root / "lonesecond";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const int backupRows = readDbSetCopy(mine / "Engine Library" / "Database2" / "m.db", "-wal", dir / "check").first;
        const fs::path target = dir / "target";
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        makeWalWithCommitsInLog(main);
        const fs::path wal(seabass::pathToUtf8(main) + "-wal");
        const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
        const fs::path second(seabass::pathToUtf8(wal) + ".seabass-restore-aside.2");
        writeFile(second, std::string(6000, 'S'), 1'700'000'000);
        const std::string liveWal = readFile(wal);
        std::string atFirst;
        std::string atSecond;
        seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &) {
            atFirst = fs::exists(aside) ? readFile(aside) : std::string();
            atSecond = fs::exists(second) ? readFile(second) : std::string();
        };
        const auto placing = overlayRestore(mineZip, target);
        seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
        const auto [rows, integrity] = readDbSetCopy(main, "-wal", dir / "check");
        std::size_t leftBeside = 0;
        for (const auto &entry : fs::directory_iterator(main.parent_path())) {
            leftBeside += seabass::pathToUtf8(entry.path().filename()).find(".seabass-restore-aside") != std::string::npos;
        }
        const bool ordered = atFirst == std::string(6000, 'S') && atSecond == liveWal;
        if (!placing.writeErrors.empty() || !ordered || leftBeside != 0 || rows != backupRows) {
            std::cerr << "case 43: errors " << placing.writeErrors.size() << ", before placing the older log at the first name "
                      << (atFirst == std::string(6000, 'S')) << " and the live one at the second " << (atSecond == liveWal)
                      << ", left " << leftBeside << ", rows " << rows << " (backup " << backupRows << ")"
                      << (placing.writeErrors.empty() ? "" : ": " + placing.writeErrors[0]) << "\n";
        }
        assert(placing.writeErrors.empty());
        assert(ordered);
        assert(leftBeside == 0 && rows == backupRows && integrity == "ok");
        std::cout << "case 43 (a lone second aside makes room: the live log is the second, the newer; the database is placed) OK\n";
    }

    // ---- Placing fails beside a live log and a stale aside its record says belongs here: the live log goes back ----
    {
        const fs::path dir = root / "livefirst";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        for (const bool startsSecond : {false, true}) {
            const std::string label = startsSecond ? "stale at .2" : "stale at the first name";
            const fs::path target = dir / (startsSecond ? "second" : "first");
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            const fs::path second(seabass::pathToUtf8(wal) + ".seabass-restore-aside.2");
            const std::string liveWal = readFile(wal);
            // The stale log, with a record naming this very main file: it
            // is eligible to go back, so only the order keeps it from
            // taking the live log's name.
            const fs::path staleAt = startsSecond ? second : aside;
            writeFile(staleAt, std::string(6000, 'S'), 1'700'000'000);
            writeAsideRecord(main, staleAt);
            // The rename fails: the restored file's temporary is gone once
            // the logs are aside and their eligibility decided. (A folder
            // in its place would not do: Windows puts that over a file.)
            // m.db itself stays as it was, so its own log may go
            // back (#511: not beside a database that changed or cannot be
            // read; case 48).
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
                fs::remove(temp);
            };
            const auto summary = overlayRestore(mineZip, target);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            std::string errors;
            for (const std::string &e : summary.writeErrors) {
                errors += e + " | ";
            }
            const bool liveBack = fs::exists(wal) && readFile(wal) == liveWal;
            const bool staleKept = fs::exists(aside) && readFile(aside) == std::string(6000, 'S')
                                   && fs::exists(fs::path(seabass::pathToUtf8(aside) + ".main"));
            const bool secondLeft = fs::exists(second) || fs::exists(fs::path(seabass::pathToUtf8(second) + ".main"));
            const bool reason = errors.find("m.db-wal.seabass-restore-aside (left by an earlier restore that stopped; m.db-wal is there again)") != std::string::npos;
            if (!liveBack || !staleKept || secondLeft || !reason) {
                std::cerr << "case 44 (" << label << "): live wal back " << liveBack << " stale aside kept at the first name with its record "
                          << staleKept << " .2 or its record left " << secondLeft << "; errors: " << errors << "\n";
            }
            assert(summary.writeErrors.size() == 1);
            assert(liveBack && staleKept && !secondLeft && reason);
        }
        std::cout << "case 44 (placing fails: the live log goes back first, an eligible stale aside stays aside with its record) OK\n";
    }

    // ---- A write-protected backup, or one reached through a link, is never vacuumed ----
    {
        const fs::path dir = root / "refused";
        fs::create_directories(dir);
        InMemoryArchiveFile built;
        InMemoryArchiveFile builtJournal;
        ArchiveOptions opts;
        opts.mainDb = fragmentedDb;
        buildArchive(built, builtJournal, dir, opts);
        auto writeZip = [&](const fs::path &path) {
            std::ofstream out(path, std::ios::binary);
            const std::vector<std::byte> &bytes = built.bytes();
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        };
        const std::string protectedMessage = "This backup is write-protected, so it is not vacuumed.";
        const std::string linkMessage = "This backup is a link to another file, so it is not vacuumed.";

        // A writable one beside them is offered: the guard is what refuses.
        const fs::path plainDir = dir / "plain";
        fs::create_directories(plainDir);
        writeZip(plainDir / "PLAIN.zip");
        assert(VacuumStickBackup::preflight(plainDir / "PLAIN.zip").reclaimableBytes > 0);

        // Read-only, as the rig keeps its references.
        const fs::path readOnlyDir = dir / "readonly";
        fs::create_directories(readOnlyDir);
        const fs::path readOnly = readOnlyDir / "REFERENCE.zip";
        writeZip(readOnly);
        fs::permissions(readOnly, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
        // A writable archive reached through a link from another folder: a
        // file symlink, or the junction Windows makes when it refuses one
        // (no Developer Mode), and that fallback once more with the file
        // link refused by the test seam, so it runs on every platform (a
        // folder symlink stands in for the junction off Windows).
        const fs::path linkTarget = dir / "TARGET.zip";
        writeZip(linkTarget);
        const fs::path linkedFolder = dir / "linked-folder";
        fs::create_directories(linkedFolder);
        writeZip(linkedFolder / "INNER.zip");

        struct Probe
        {
            fs::path path;
            fs::path folder;
            fs::path bytesAt;
            std::string message;
            std::string label;
            bool fileLink = true;  // false: a link to a folder, named like a backup
        };
        std::vector<Probe> probes{Probe{readOnly, readOnlyDir, readOnly, protectedMessage, "write-protected", true}};
        const bool noLinks = seabass::testing::diskHoldsNoLinks(dir);
        if (noLinks) {
            std::cout << "case 45: a backup reached through a link NOT CHECKED here: this disk holds no links\n";
        }
        for (const bool refuseFileLink : {false, true}) {
            if (noLinks) {
                break;
            }
            const fs::path linkDir = dir / (refuseFileLink ? "links-fallback" : "links");
            fs::create_directories(linkDir);
            const fs::path link = linkDir / "LINKED.zip";
            const seabass::testing::MadeLink made =
                seabass::testing::linkFileOrFolder(linkTarget, linkedFolder, link, refuseFileLink);
            std::cout << "case 45: " << (refuseFileLink ? "file link refused by the test seam" : "link")
                      << ": made a " << (made.kind.empty() ? "nothing" : made.kind);
            if (!made.fileLinkRefused.empty()) {
                std::cout << " (file link refused: " << made.fileLinkRefused << ")";
            }
            std::cout << "\n";
            if (!made.error.empty()) {
                std::cerr << "case 45: no link made: " << made.error << "\n";
            }
            assert(made.error.empty() && !made.kind.empty());
            assert(!refuseFileLink || made.kind != "file symlink");
            const bool fileLink = made.kind == "file symlink";
            probes.push_back(Probe{link, linkDir, fileLink ? linkTarget : linkedFolder / "INNER.zip", linkMessage,
                                   "link (" + made.kind + ")", fileLink});
        }
        for (const Probe &probe : probes) {
            const std::string before = readFile(probe.bytesAt);
            const VacuumPreflight pre = VacuumStickBackup::preflight(probe.path);
            VacuumStickBackupOptions options;
            options.archivePath = probe.path;
            options.freeSpaceMarginBytes = 0;
            const VacuumOutcome outcome = VacuumStickBackup::execute(options);
            // describe() takes a file: the listing hands it no folder (it lists
            // regular files only), so a link to a folder is not described.
            const auto description = probe.fileLink ? seabass::application::RestoreStickBackup::describe(probe.path, true)
                                                    : seabass::application::StickBackupDescription{};
            const auto listed = seabass::application::ManageStickBackups::list(probe.folder, "");
            const bool identical = readFile(probe.bytesAt) == before;
            std::error_code linkEc;
            const bool stillALink = probe.message != linkMessage
                || seabass::infrastructure::isSymlinkOrJunction(probe.path, linkEc);
            bool listedNothingReclaimable = true;
            for (const auto &row : listed) {
                listedNothingReclaimable = listedNothingReclaimable && row.vacuumReclaimableBytes == 0 && !row.vacuumSuggested;
            }
            if (outcome.status != VacuumOutcome::Status::Refused || !identical || !stillALink || pre.reclaimableBytes != 0
                || description.vacuumReclaimableBytes != 0 || listed.size() != (probe.fileLink ? 1u : 0u)
                || !listedNothingReclaimable) {
                std::cerr << "case 45 (" << probe.label << "): status " << int(outcome.status) << " \"" << outcome.message
                          << "\", byte-identical " << identical << ", still a link " << stillALink << ", preflight reclaimable "
                          << pre.reclaimableBytes << ", described " << description.vacuumReclaimableBytes << ", listed "
                          << (listed.empty() ? 0 : listed[0].vacuumReclaimableBytes) << "\n";
            }
            assert(outcome.status == VacuumOutcome::Status::Refused && outcome.message == probe.message);
            assert(identical && stillALink);
            assert(pre.refused == probe.message && pre.reclaimableBytes == 0 && !pre.suggested);
            assert(description.vacuumReclaimableBytes == 0 && !description.vacuumSuggested);
            assert(listedNothingReclaimable);
            assert(listed.size() == (probe.fileLink ? 1u : 0u));
            if (probe.fileLink) {
                assert(description.vacuumRefusal == probe.message);
                assert(listed.size() == 1 && listed[0].description.vacuumRefusal == probe.message);
                assert(listed[0].deleteRefusal.find("so it is not vacuumed or deleted.") != std::string::npos
                       && "one sentence on the row for both");
            }
            assert(!fs::exists(VacuumStickBackup::temporaryPathFor(probe.path))
                   && !fs::exists(VacuumStickBackup::workingPathFor(probe.path)));
        }
        // A backup inside a linked folder is a file of its own: offered.
        for (const Probe &probe : probes) {
            if (probe.fileLink) {
                continue;
            }
            const VacuumPreflight inside = VacuumStickBackup::preflight(probe.path / "INNER.zip");
            if (!inside.refused.empty() || inside.reclaimableBytes == 0) {
                std::cerr << "case 45 (" << probe.label << "): a backup inside it refused \"" << inside.refused
                          << "\", reclaimable " << inside.reclaimableBytes << ", error \"" << inside.error << "\"\n";
            }
            assert(inside.refused.empty() && inside.reclaimableBytes > 0);
            const std::string unlinked = seabass::testing::unlinkFolder(probe.path);
            if (!unlinked.empty()) {
                std::cerr << "case 45: " << unlinked << "\n";
            }
            assert(unlinked.empty());
        }
        fs::permissions(readOnly, fs::perms::owner_write, fs::perm_options::add);
        std::cout << "case 45 (a write-protected backup and one reached through a link are refused, untouched, and not counted) OK\n";
    }

    fs::remove_all(root);
    std::cout << "backup_archive_vacuum_test: all cases passed\n";
    // ---- A checkpointed WAL database with the empty -wal a Mac leaves beside it ----
    // Every Engine database written in WAL mode on macOS (Engine DJ, or
    // Seabass there) carries a 0-byte m.db-wal and an m.db-shm after the
    // last connection closes: Apple's SQLite keeps them. A real stick, so
    // the backup, the vacuum and the next backup see it too.
    {
        const fs::path dir = root / "emptywal";
        const fs::path stick = dir / "stick";
        makeCheckpointedWalStick(stick);
        const fs::path mainDb = stick / "Engine Library" / "Database2" / "m.db";
        writeFile(fs::path(seabass::pathToUtf8(mainDb) + "-wal"), std::string(), 1'700'000'000);
        writeFile(fs::path(seabass::pathToUtf8(mainDb) + "-shm"), std::string(32'768, '\0'), 1'700'000'000);
        assert(fs::file_size(fs::path(seabass::pathToUtf8(mainDb) + "-wal")) == 0);

        seabass::application::BackupStickOptions options;
        options.stickRoot = stick;
        options.archivePath = dir / "EMPTYWAL.zip";
        options.stickIdentifier = "uuid-emptywal";
        options.stickLabel = "EMPTYWAL";
        options.readLibraryFingerprint = [] { return std::string(); };
        const seabass::application::BackupStickOutcome first = seabass::application::BackupStick::execute(options);
        assert(first.status == seabass::application::BackupOutcomeStatus::Complete);
        assert(first.databaseCaptured);
        {
            PosixArchiveFile onDisk(options.archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(onDisk);
            assert(reader.findEntry("Engine Library/Database2/m.db"));
            const auto wal = reader.findEntry("Engine Library/Database2/m.db-wal");
            std::cout << "  emptywal: the backup holds the -wal: "
                      << (wal ? "yes, " + std::to_string(reader.entries()[*wal].size) + " bytes" : "no")
                      << ", the -shm: " << (reader.findEntry("Engine Library/Database2/m.db-shm") ? "yes" : "no") << "\n";
        }
        // Nothing to reclaim: no free pages, and an empty -wal holds no
        // frame to fold in.
        VacuumStickBackupOptions voptions;
        voptions.archivePath = options.archivePath;
        const VacuumPreflight pre = VacuumStickBackup::preflight(options.archivePath);
        std::cout << "  emptywal: preflight suggested=" << pre.suggested << " sqliteFreeBytes=" << pre.sqliteFreeBytes
                  << " deadBytes=" << pre.deadBytes << " reclaimable=" << pre.reclaimableBytes << "\n";
        const VacuumOutcome vacuumed = VacuumStickBackup::execute(voptions);
        std::cout << "  emptywal: vacuum status=" << static_cast<int>(vacuumed.status) << " databasesVacuumed="
                  << vacuumed.databasesVacuumed << "\n";
        // The stick unchanged, the next backup has nothing to do, whatever
        // the vacuum did: the empty -wal is not a change.
        const seabass::application::BackupPreview preview = seabass::application::BackupStick::preview(options);
        assert(preview.error.empty());
        std::cout << "  emptywal: next backup databaseChanged=" << preview.databaseChanged << " bytesToRead="
                  << preview.bytesToRead << " added=" << preview.added << " changed=" << preview.changed << "\n";
        assert(!preview.databaseChanged);
        assert(preview.bytesToRead == 0 && preview.added == 0 && preview.changed == 0);
        const seabass::application::BackupStickOutcome second = seabass::application::BackupStick::execute(options);
        assert(second.status == seabass::application::BackupOutcomeStatus::NothingToDo);
        // And a second vacuum has nothing left to suggest.
        const VacuumPreflight again = VacuumStickBackup::preflight(options.archivePath);
        std::cout << "  emptywal: preflight again suggested=" << again.suggested << " reclaimable=" << again.reclaimableBytes << "\n";
        assert(!again.suggested);
        // What the backup restores is whole.
        const fs::path target = dir / "target";
        fs::create_directories(target);
        const seabass::application::RestoreSummary summary = overlayRestore(options.archivePath, target);
        assert(summary.status != seabass::application::RestoreSummary::Status::Failed);
        assert(summary.writeErrors.empty());
        assert(integrityCheck(target / "Engine Library" / "Database2" / "m.db") == "ok");
        std::cout << "case 46 (a checkpointed WAL database with the 0-byte -wal a Mac leaves: backed up, nothing to "
                     "reclaim twice, the next backup sees no change, the restore is whole) OK\n";
    }

    // ---- The restore-aside record stores the mtime as a Unix second ----
    // restoreAsideMainRecord() is the record a restore writes beside a
    // log it moves aside: line 3 is the main file's mtime, a file on the
    // stick, so it must be a Unix second on every platform (#277). Set
    // with setLastWriteTime, not fs::last_write_time: under MinGW the
    // latter sets whole seconds and truncates, so the half second here
    // would be lost.
    {
        using namespace std::chrono;
        const fs::path dir = root / "asiderecord";
        const fs::path main = dir / "m.db";
        writeFile(main, "aside record content", 1'700'000'000);
        auto recordLines = [](const std::string &record) {
            std::istringstream in(record);
            std::vector<std::string> lines;
            std::string line;
            while (std::getline(in, line)) {
                lines.push_back(line);
            }
            return lines;
        };
        seabass::infrastructure::setLastWriteTime(
            main, seabass::infrastructure::toFileClock(sys_seconds{seconds{1700000000}} + milliseconds{500}));
        const std::vector<std::string> lines = recordLines(seabass::application::restoreAsideMainRecord(main));
        if (lines.size() != 4 || lines[0] != "seabass-restore-aside-main\t2"
            || lines[1] != std::to_string(fs::file_size(main)) || lines[2] != "1700000000") {
            std::cerr << "case 47: record \"" << seabass::application::restoreAsideMainRecord(main) << "\"\n";
            return 1;
        }
        std::cout << "case 47 (the restore-aside record's line 3 is the mtime as a Unix second, fractional "
                     "included) OK\n";
    }

    // ---- Placing fails: a log goes back only beside the database it was moved from (#511) ----
    // The restored m.db cannot be put in place, so the log this run moved
    // aside is put back. Not when another program wrote m.db meanwhile, or
    // when m.db cannot be read to tell: SQLite would call the database
    // damaged, or play the old changes into it. It is kept aside then, its
    // record with it, and the error says so. The write keeps size and time,
    // as on FAT where times go in 2 s steps: only the content tells.
    {
        const fs::path dir = root / "putbackcheck";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        enum class Meanwhile
        {
            Nothing,
            WrittenByAnother,
            Unreadable,
        };
        int checked = 0;
        for (const std::string suffix : {"-wal", "-journal"}) {
            for (const Meanwhile meanwhile : {Meanwhile::Nothing, Meanwhile::WrittenByAnother, Meanwhile::Unreadable}) {
                const std::string label = suffix
                                          + (meanwhile == Meanwhile::Nothing            ? " unchanged"
                                             : meanwhile == Meanwhile::WrittenByAnother ? " written by another program"
                                                                                        : " unreadable");
                const fs::path target = dir / ("t" + std::to_string(checked++));
                const fs::path main = target / "Engine Library" / "Database2" / "m.db";
                if (suffix == "-wal") {
                    makeWalWithCommitsInLog(main);
                } else {
                    const auto [hotMain, hotJournal] = makeHotJournalPair(dir / ("hot" + std::to_string(checked)));
                    fs::create_directories(main.parent_path());
                    fs::copy_file(hotMain, main);
                    fs::copy_file(hotJournal, fs::path(seabass::pathToUtf8(main) + "-journal"));
                }
                const fs::path log(seabass::pathToUtf8(main) + suffix);
                const fs::path aside(seabass::pathToUtf8(log) + ".seabass-restore-aside");
                const fs::path record(seabass::pathToUtf8(aside) + ".main");
                const std::string logBytes = readFile(log);
                std::string theirs;
                std::shared_ptr<void> unreadable;
                seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                    // The log is aside by now, with its record.
                    assert(fs::exists(aside) && fs::exists(record) && !fs::exists(log));
                    if (meanwhile == Meanwhile::Unreadable) {
                        // The rename fails, and m.db cannot be read.
                        unreadable = makeUnreadable(destination);
                        return;
                    }
                    // The restored file's temporary is gone: the rename
                    // fails, and m.db stays where it is.
                    const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
                    fs::remove(temp);
                    if (meanwhile == Meanwhile::WrittenByAnother) {
                        // Another program writes one page of m.db in
                        // place: same size, same time.
                        const auto time = fs::last_write_time(destination);
                        std::string bytes = readFile(destination);
                        bytes[bytes.size() - 100] = static_cast<char>(bytes[bytes.size() - 100] ^ 0x5a);
                        {
                            std::ofstream out(destination, std::ios::binary | std::ios::trunc);
                            out << bytes;
                        }
                        fs::last_write_time(destination, time);
                        theirs = bytes;
                    }
                };
                const auto summary = overlayRestore(mineZip, target);
                seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
                std::string errors;
                for (const std::string &e : summary.writeErrors) {
                    errors += e + " | ";
                }
                std::string warnings;
                for (const std::string &w : summary.warnings) {
                    warnings += w + " | ";
                }
                const std::string logName = "m.db" + suffix;
                const std::string asideName = logName + ".seabass-restore-aside";
                const bool logBack = fs::exists(log) && readFile(log) == logBytes;
                const bool keptWhole = fs::exists(aside) && readFile(aside) == logBytes && fs::exists(record);
                bool ok = summary.writeErrors.size() == 1;
                if (meanwhile == Meanwhile::Nothing) {
                    ok = ok && logBack && !fs::exists(aside) && !fs::exists(record)
                         && errors.find(logName + " beside it put back") != std::string::npos;
                } else {
                    const std::string why = meanwhile == Meanwhile::WrittenByAnother
                                                ? asideName + " (m.db was written while it was moved aside"
                                                : asideName + " (m.db could not be read";
                    ok = ok && !fs::exists(log) && keptWhole && errors.find("kept aside: " + why) != std::string::npos
                         && errors.find(logName + " beside it put back") == std::string::npos
                         && errors.find("restore again") != std::string::npos
                         // Said once, in the error: not again as left by an earlier restore.
                         && warnings.find(asideName) == std::string::npos;
                    if (meanwhile == Meanwhile::WrittenByAnother) {
                        ok = ok && fs::is_regular_file(main) && readFile(main) == theirs;  // as that program left it
                    }
                }
                if (!ok) {
                    std::cerr << "case 48 (" << label << "): log back " << logBack << ", kept aside whole with its record "
                              << keptWhole << "; errors: " << errors << " warnings: " << warnings << "\n";
                }
                assert(ok);
            }
        }
        std::cout << "case 48 (#511: placing fails; the log goes back only beside an unchanged database; written "
                     "by another program or unreadable, it is kept aside with its record and the error says so) OK\n";
    }

    // ---- Placing fails: a log an earlier restore left, or a name taken meanwhile (#511) ----
    // A log an earlier restore that stopped left aside is taken along when
    // its record names m.db then. Another program may write m.db after that:
    // right before its rename, it is asked again, like this run's own. And
    // where another program made a new log under the name meanwhile, this
    // run's own stays aside, as one in doubt. Each kept log is named once,
    // in the error, with what to do; the sweep does not name it again.
    {
        const fs::path dir = root / "putbackearlier";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        enum class Variant
        {
            LiveAndEarlierUnreadable,  // neither read nor replaced
            EarlierAloneWritten,       // m.db written in place, same size and time
            NameTaken,                 // another program makes a new m.db-wal
        };
        const std::string advice = "Don't use the stick in players, rekordbox or Engine DJ yet. Close other programs that "
                                   "use it, then restore again. That replaces the library with the one in the backup, "
                                   "and the changes in the log";
        int n = 0;
        for (const Variant variant : {Variant::LiveAndEarlierUnreadable, Variant::EarlierAloneWritten, Variant::NameTaken}) {
            const std::string label = variant == Variant::LiveAndEarlierUnreadable ? "live and earlier, m.db unreadable"
                                      : variant == Variant::EarlierAloneWritten    ? "earlier alone, m.db written"
                                                                                   : "the name taken meanwhile";
            const fs::path target = dir / ("t" + std::to_string(n++));
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            const fs::path second(seabass::pathToUtf8(wal) + ".seabass-restore-aside.2");
            const fs::path asideRecord(seabass::pathToUtf8(aside) + ".main");
            const fs::path secondRecord(seabass::pathToUtf8(second) + ".main");
            const std::string liveWal = readFile(wal);
            const std::string stale(6000, 'S');
            const std::string theirWal(4096, 'N');
            if (variant == Variant::EarlierAloneWritten) {
                // Its log folded into m.db, which grows by a table, so its
                // header is not the backup's and it is placed; no live log
                // beside it.
                sqlite3 *db = openDb(main);
                execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
                execSql(db, "CREATE TABLE extra(x BLOB); INSERT INTO extra VALUES (randomblob(20000));");
                execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
                sqlite3_close(db);
                removeEmptySidecars(main);
                assert(!fs::exists(wal));
            }
            if (variant != Variant::NameTaken) {
                // Its record names this very m.db: it may go back, as far
                // as the first look can tell.
                writeFile(aside, stale, 1'700'000'000);
                writeAsideRecord(main, aside);
            }
            std::string theirs;
            std::shared_ptr<void> unreadable;
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                if (variant == Variant::LiveAndEarlierUnreadable) {
                    unreadable = makeUnreadable(destination);
                    return;
                }
                const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
                fs::remove(temp);
                if (variant == Variant::EarlierAloneWritten) {
                    const auto time = fs::last_write_time(destination);
                    std::string bytes = readFile(destination);
                    bytes[bytes.size() - 100] = static_cast<char>(bytes[bytes.size() - 100] ^ 0x5a);
                    {
                        std::ofstream out(destination, std::ios::binary | std::ios::trunc);
                        out << bytes;
                    }
                    fs::last_write_time(destination, time);
                    theirs = bytes;
                } else {
                    assert(!fs::exists(wal));
                    writeFile(wal, theirWal, 1'700'000'000);
                }
            };
            const auto summary = overlayRestore(mineZip, target);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            std::string errors;
            for (const std::string &e : summary.writeErrors) {
                errors += e + " | ";
            }
            std::string warnings;
            for (const std::string &w : summary.warnings) {
                warnings += w + " | ";
            }
            const auto has = [&](const std::string &text) { return errors.find(text) != std::string::npos; };
            bool ok = summary.writeErrors.size() == 1 && has(advice) && warnings.find("seabass-restore-aside") == std::string::npos;
            const bool staleKept = fs::exists(aside) && readFile(aside) == stale && fs::exists(asideRecord);
            switch (variant) {
            case Variant::LiveAndEarlierUnreadable:
                ok = ok && !fs::exists(wal) && staleKept && fs::exists(second) && readFile(second) == liveWal
                     && fs::exists(secondRecord) && has("m.db-wal.seabass-restore-aside.2 (m.db could not be read")
                     && has("m.db-wal.seabass-restore-aside (left by an earlier restore that stopped; m.db could not be read");
                break;
            case Variant::EarlierAloneWritten:
                ok = ok && !fs::exists(wal) && staleKept && !fs::exists(second) && readFile(main) == theirs
                     && has("m.db-wal.seabass-restore-aside (left by an earlier restore that stopped; m.db was written while it was "
                            "moved aside");
                break;
            case Variant::NameTaken:
                ok = ok && fs::exists(wal) && readFile(wal) == theirWal && fs::exists(aside) && readFile(aside) == liveWal
                     && fs::exists(asideRecord)
                     && has("m.db-wal.seabass-restore-aside (m.db-wal is there again, made by another program perhaps)");
                break;
            }
            if (!ok) {
                std::cerr << "case 49 (" << label << "): m.db-wal there " << fs::exists(wal) << ", earlier aside kept with its record "
                          << staleKept << ", .2 there " << fs::exists(second) << "; errors: " << errors
                          << " warnings: " << warnings << "\n";
            }
            assert(ok);
        }
        std::cout << "case 49 (#511: placing fails; a log an earlier restore left is asked again before it goes back, "
                     "a name taken meanwhile keeps this run's log aside; each named once, with what to do) OK\n";
    }


    // ---- Putting a log back after a failed placing, the rest of #511 ----
    // A: another program makes a new m.db-wal between the check and the
    //    rename: theirs stays, ours stays aside (no rename over a name).
    // B: the same at the end-of-restore sweep.
    // C, D: m.db cannot be read at either look, as one another program
    //    holds: its size and time decide (as Undo does, #492).
    // E, F: the -shm goes back only with its -wal.
    // G: the restore refuses after the move (the folder flush fails) and
    //    m.db was written meanwhile.
    // H: the stick is taken out: the advice says so, not "close programs".
    // I: a log an earlier restore left goes back, and the error says so.
    {
        const fs::path dir = root / "putbackrest";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path other = dir / "other";
        writeFile(other / "Tracks" / "other.mp3", std::string(1000, 'o'), 1'700'000'000);
        const fs::path otherZip = dir / "OTHER.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(other, otherZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const std::string advice = "Don't use the stick in players, rekordbox or Engine DJ yet. Close other programs that "
                                   "use it, then restore again. That replaces the library with the one in the backup, "
                                   "and the changes in the log";
        const auto failTemp = [](const fs::path &destination) {
            const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
            fs::remove(temp);
        };
        const auto writeInPlace = [](const fs::path &file) {  // one page, same size and time
            const auto time = fs::last_write_time(file);
            std::string bytes = readFile(file);
            bytes[bytes.size() - 100] = static_cast<char>(bytes[bytes.size() - 100] ^ 0x5a);
            {
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out << bytes;
            }
            fs::last_write_time(file, time);
        };
        const std::string theirWal(4096, 'N');
        int failures = 0;
        for (const char label : std::string("ABCDEFGHI")) {
            const fs::path target = dir / std::string(1, label);
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            makeWalWithCommitsInLog(main);
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path shm(seabass::pathToUtf8(main) + "-shm");
            const fs::path aside(seabass::pathToUtf8(wal) + ".seabass-restore-aside");
            const fs::path shmAside(seabass::pathToUtf8(shm) + ".seabass-restore-aside");
            const fs::path record(seabass::pathToUtf8(aside) + ".main");
            const std::string liveWal = readFile(wal);
            const std::string stale(6000, 'S');
            const std::string index(32768, 'H');
            fs::path zip = mineZip;
            if (label == 'B') {
                // An earlier restore's: m.db-wal aside, its record naming m.db.
                fs::rename(wal, aside);
                writeAsideRecord(main, aside);
                zip = otherZip;  // does not place m.db: the sweep puts the log back
            }
            if (label == 'E' || label == 'F') {
                writeFile(shm, index, 1'700'000'000);
            }
            if (label == 'I') {
                // m.db with its log folded in and a table more, so it is
                // placed; an earlier restore's log beside it, which may go back.
                sqlite3 *db = openDb(main);
                execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
                execSql(db, "CREATE TABLE extra(x BLOB); INSERT INTO extra VALUES (randomblob(20000));");
                execSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
                sqlite3_close(db);
                removeEmptySidecars(main);
                writeFile(aside, stale, 1'700'000'000);
                writeAsideRecord(main, aside);
            }
            if (label == 'C' || label == 'D') {
                seabass::infrastructure::stick_backup::setMainFileRecordReadFailsForTests(
                    [&](const fs::path &file) { return file.lexically_normal() == main.lexically_normal(); });
            }
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                if (label == 'H') {
                    fs::rename(target / "Engine Library", dir / "H-away");  // the stick is gone
                    return;
                }
                failTemp(destination);
                if (label == 'D') {
                    std::ofstream(destination, std::ios::binary | std::ios::app) << std::string(4096, 'g');
                }
                if (label == 'E') {
                    writeInPlace(destination);
                }
            };
            seabass::application::restorePutBackHookForTesting = [&](const fs::path &side) {
                if ((label == 'A' || label == 'B') && side == wal) {
                    writeFile(wal, theirWal, 1'700'000'000);
                }
            };
            bool flipped = false;
            int failFlushes = 0;
            if (label == 'G') {
                seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
                seabass::application::restoreDatabaseStepHookForTesting = [&](const fs::path &destination) {
                    if (!flipped && fs::exists(aside)) {
                        flipped = true;
                        writeInPlace(destination);
                        failFlushes = 1;  // the flush that makes the move durable
                    }
                };
                seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &) {
                    if (failFlushes > 0) {
                        --failFlushes;
                        return std::make_error_code(std::errc::io_error);
                    }
                    return std::error_code();
                });
            }
            const auto summary = overlayRestore(zip, target);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            seabass::application::restorePutBackHookForTesting = nullptr;
            seabass::application::restoreDatabaseStepHookForTesting = nullptr;
            seabass::infrastructure::setDirectorySyncFailureForTests({});
            seabass::infrastructure::stick_backup::setMainFileRecordReadFailsForTests({});
            std::string errors;
            for (const std::string &e : summary.writeErrors) {
                errors += e + " | ";
            }
            std::string warnings;
            for (const std::string &w : summary.warnings) {
                warnings += w + " | ";
            }
            const auto has = [&](const std::string &text) { return errors.find(text) != std::string::npos; };
            const bool ownKept = fs::exists(aside) && readFile(aside) == liveWal && fs::exists(record);
            const bool walBack = fs::exists(wal) && readFile(wal) == liveWal;
            bool ok = false;
            switch (label) {
            case 'A':
                ok = summary.writeErrors.size() == 1 && fs::exists(wal) && readFile(wal) == theirWal && ownKept
                     && has("m.db-wal.seabass-restore-aside (m.db-wal is there again, made by another program perhaps)")
                     && has(advice) && warnings.find("seabass-restore-aside") == std::string::npos;
                break;
            case 'B':
                ok = fs::exists(wal) && readFile(wal) == theirWal && ownKept
                     && warnings.find("m.db-wal.seabass-restore-aside was kept") != std::string::npos
                     && warnings.find("m.db-wal is there now") != std::string::npos;
                break;
            case 'C':
                ok = summary.writeErrors.size() == 1 && walBack && !fs::exists(aside) && has("m.db-wal beside it put back");
                break;
            case 'D':
                ok = summary.writeErrors.size() == 1 && !fs::exists(wal) && ownKept
                     && has("m.db-wal.seabass-restore-aside (m.db was written while it was moved aside") && has(advice);
                break;
            case 'E':
                // The -shm is an index SQLite rebuilds: not named, and not kept.
                ok = summary.writeErrors.size() == 1 && !fs::exists(wal) && ownKept && !fs::exists(shm)
                     && !fs::exists(shmAside) && !has("m.db-shm") && has(advice);
                break;
            case 'F':
                ok = summary.writeErrors.size() == 1 && walBack && fs::exists(shm) && readFile(shm) == index
                     && !fs::exists(shmAside);
                break;
            case 'G':
                ok = flipped && summary.writeErrors.size() == 1 && !fs::exists(wal) && ownKept
                     && has("could not restore Engine Library/Database2/m.db: the drive did not confirm")
                     && has("kept aside: m.db-wal.seabass-restore-aside (m.db was written while it was moved aside")
                     && has(advice) && !has("could not all be put back");
                break;
            case 'H':
                ok = summary.writeErrors.size() == 1 && has("The stick was taken out") && !has("Close other programs");
                break;
            case 'I':
                ok = summary.writeErrors.size() == 1 && fs::exists(wal) && readFile(wal) == stale && !fs::exists(aside)
                     && !fs::exists(record)
                     && has("m.db-wal put back from m.db-wal.seabass-restore-aside, left by an earlier restore that stopped");
                break;
            }
            if (!ok) {
                ++failures;
                std::cerr << "case 50 " << label << ": m.db-wal there " << fs::exists(wal) << " (ours " << walBack
                          << "), ours kept aside with its record " << ownKept << ", m.db-shm there " << fs::exists(shm)
                          << ", its aside there " << fs::exists(shmAside) << "; errors: " << errors
                          << " warnings: " << warnings << "\n";
            }
        }
        assert(failures == 0);
        std::cout << "case 50 (#511: no rename over a log another program made, at put-back and sweep; size and time "
                     "for a database held at both looks; -shm only with its -wal; refused after the move; stick "
                     "taken out; an earlier log put back is named) OK\n";
    }


    // ---- A log kept in doubt is not lost sight of by the next backup (#511) ----
    // A restore could not place m.db, and another program wrote m.db
    // meanwhile, so the restore kept m.db's log aside. The person backs the
    // stick up instead of restoring again. Its record names another m.db
    // now, as the old log of a database a restore replaced would; but m.db
    // may lack that log's changes, or with a -journal be half written. So
    // the backup keeps its earlier copy of the set and is not complete.
    {
        const fs::path dir = root / "doubtbackup";
        const fs::path mine = dir / "mine";
        makeCheckpointedWalStick(mine);
        const fs::path mineZip = dir / "MINE.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(mine, mineZip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        int failures = 0;
        for (const std::string suffix : {"-wal", "-journal"}) {
            const fs::path stick = dir / ("stick" + suffix);
            const fs::path main = stick / "Engine Library" / "Database2" / "m.db";
            if (suffix == "-wal") {
                makeWalWithCommitsInLog(main);
            } else {
                const auto [hotMain, hotJournal] = makeHotJournalPair(dir / "hot");
                fs::create_directories(main.parent_path());
                fs::copy_file(hotMain, main);
                fs::copy_file(hotJournal, fs::path(seabass::pathToUtf8(main) + "-journal"));
            }
            writeFile(stick / "Tracks" / "song.mp3", std::string(3000, 's'), 1'700'000'000);
            const fs::path stickZip = dir / ("STICK" + suffix + ".zip");
            const auto first = seabass::application::BackupStick::execute(backupOptionsFor(stick, stickZip));
            assert(first.status == seabass::application::BackupOutcomeStatus::Complete);
            const fs::path aside(seabass::pathToUtf8(main) + suffix + ".seabass-restore-aside");
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
                fs::remove(temp);
                const auto time = fs::last_write_time(destination);
                std::string bytes = readFile(destination);
                bytes[bytes.size() - 100] = static_cast<char>(bytes[bytes.size() - 100] ^ 0x5a);
                {
                    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
                    out << bytes;
                }
                fs::last_write_time(destination, time);
            };
            const auto restored = overlayRestore(mineZip, stick);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            assert(restored.writeErrors.size() == 1 && fs::exists(aside));
            const auto next = seabass::application::BackupStick::execute(backupOptionsFor(stick, stickZip));
            const std::string db = "Engine Library/Database2/m.db";
            const bool keptOld = std::find(next.unfinishedRestoreKept.begin(), next.unfinishedRestoreKept.end(), db)
                                 != next.unfinishedRestoreKept.end();
            PosixArchiveFile archiveFile(stickZip, PosixArchiveFile::OpenMode::ReadOnly);
            const auto reader = Zip64Reader::tryOpen(archiveFile);
            assert(reader);
            const BackupStatus written =
                BackupManifest::parse(reader->readEntryToString(*reader->findEntry(ManifestEntryName)))->status;
            // The other way out, for someone who keeps the library on the
            // stick rather than restore again.
            const bool wayOut =
                next.unfinishedRestore.find("the library and that file off the stick") != std::string::npos
                && next.unfinishedRestore.find("If anything is missing, restore again instead.") != std::string::npos
                && next.unfinishedRestore.find("first copy this backup") != std::string::npos
                && next.unfinishedRestore.find(
                       "open the stick in Engine DJ and check that all playlists and tracks are there")
                       != std::string::npos;
            const bool ok = next.notAllRead && written != BackupStatus::Complete && keptOld
                            && next.unfinishedRestore.find(db) != std::string::npos && wayOut;
            if (!ok) {
                ++failures;
                std::cerr << "case 51 (" << suffix << "): not all read " << next.notAllRead << ", backup status "
                          << static_cast<int>(written) << ", keeps its earlier copy " << keptOld << "; said: \""
                          << next.unfinishedRestore << "\"\n";
            }
        }
        assert(failures == 0);
        std::cout << "case 51 (#511: a log a failed restore kept in doubt: the next backup keeps its earlier copy of "
                     "the set and is not complete) OK\n";
    }


    // ---- The backup's own log goes in only beside the database just placed (#511) ----
    // The backup holds m.db with its -wal. The restore places m.db, then
    // writes the backup's -wal and renames it in. Another program that
    // writes m.db in between (in place, same size and time: only the content
    // tells), or makes its own m.db-wal, must not find the backup's log put
    // beside or over it: the log stays under its temporary name, which marks
    // m.db as standing without its log (#481), and the error says so.
    {
        const fs::path dir = root / "backuplog";
        const fs::path source = dir / "source";
        const fs::path sourceMain = source / "Engine Library" / "Database2" / "m.db";
        makeWalWithCommitsInLog(sourceMain);
        const std::string backupWal = readFile(fs::path(seabass::pathToUtf8(sourceMain) + "-wal"));
        const fs::path zip = dir / "WITHLOG.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(source, zip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const std::string advice = "Don't use the stick in players, rekordbox or Engine DJ yet. Close other programs that "
                                   "use it, then restore again.";
        const std::string theirWal(4096, 'N');
        int failures = 0;
        // T: only m.db's time changed, its content is the backup's: the log
        // goes in. R: m.db cannot be read any more (held, perhaps), though
        // it could be when placed: the log is kept. J: another program made
        // m.db-journal: the backup's -wal does not go in beside it.
        for (const char label : std::string("UWNTRJ")) {
            const fs::path target = dir / std::string(1, label);
            makeCheckpointedWalStick(target);  // m.db of other content, no -wal
            const fs::path main = target / "Engine Library" / "Database2" / "m.db";
            const fs::path wal(seabass::pathToUtf8(main) + "-wal");
            const fs::path mark(seabass::pathToUtf8(wal) + ".seabass-restore-tmp");
            bool acted = false;
            seabass::application::restoreDatabaseStepHookForTesting = [&](const fs::path &destination) {
                if (acted || destination != wal || label == 'U') {
                    return;
                }
                acted = true;
                if (label == 'W') {
                    const auto time = fs::last_write_time(main);
                    std::string bytes = readFile(main);
                    bytes[bytes.size() - 100] = static_cast<char>(bytes[bytes.size() - 100] ^ 0x5a);
                    {
                        std::ofstream out(main, std::ios::binary | std::ios::trunc);
                        out << bytes;
                    }
                    fs::last_write_time(main, time);
                } else if (label == 'T') {
                    fs::last_write_time(main, fs::last_write_time(main) + std::chrono::seconds(10));
                } else if (label == 'R') {
                    seabass::infrastructure::stick_backup::setMainFileRecordReadFailsForTests(
                        [main](const fs::path &path) { return path == main; });
                } else if (label == 'J') {
                    writeFile(fs::path(seabass::pathToUtf8(main) + "-journal"), theirWal, 1'700'000'000);
                } else {
                    writeFile(wal, theirWal, 1'700'000'000);
                }
            };
            const auto summary = overlayRestore(zip, target);
            seabass::application::restoreDatabaseStepHookForTesting = nullptr;
            seabass::infrastructure::stick_backup::setMainFileRecordReadFailsForTests({});
            std::string errors;
            for (const std::string &e : summary.writeErrors) {
                errors += e + " | ";
            }
            const auto has = [&](const std::string &text) { return errors.find(text) != std::string::npos; };
            const bool markKept = fs::exists(mark) && readFile(mark) == backupWal;
            // Said once, in the error: not again as a mark the sweep left.
            const bool saidTwice = std::any_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &w) {
                return w.find("m.db-wal.seabass-restore-tmp was kept") != std::string::npos;
            });
            bool ok = !saidTwice;
            if (!ok) {
            } else if (label == 'U' || label == 'T') {
                ok = (label == 'U' || acted) && summary.writeErrors.empty() && fs::exists(wal)
                     && readFile(wal) == backupWal && !fs::exists(mark);
            } else if (label == 'R') {
                ok = acted && summary.writeErrors.size() == 1 && !fs::exists(wal) && markKept
                     && has("m.db could not be read after it was restored") && has(advice);
            } else if (label == 'J') {
                ok = acted && summary.writeErrors.size() == 1 && !fs::exists(wal) && markKept
                     && readFile(fs::path(seabass::pathToUtf8(main) + "-journal")) == theirWal
                     && has("m.db-journal is there") && has(advice);
            } else if (label == 'W') {
                ok = acted && summary.writeErrors.size() == 1 && !fs::exists(wal) && markKept
                     && has("m.db was written after it was restored") && has(advice);
            } else {
                ok = acted && summary.writeErrors.size() == 1 && fs::exists(wal) && readFile(wal) == theirWal && markKept
                     && has("m.db-wal is there") && has(advice);
            }
            if (!ok) {
                ++failures;
                std::cerr << "case 52 " << label << ": hook ran " << acted << ", m.db-wal there " << fs::exists(wal)
                          << ", the backup's log kept under its temporary name " << markKept << ", named twice " << saidTwice
                          << "; errors: " << errors
                          << "\n";
            }
        }
        assert(failures == 0);
        std::cout << "case 52 (#511: the backup's own log goes in only beside the database just placed, never over "
                     "another program's log) OK\n";
    }


    // ---- A backup with both logs is restored whole (#511) ----
    // m.db with an empty -journal and a -wal with rows: the restore places
    // m.db, then the -journal, then the -wal. The -journal the same run
    // just placed is not another program's log.
    {
        const fs::path dir = root / "bothlogs";
        const fs::path source = dir / "source";
        const fs::path sourceMain = source / "Engine Library" / "Database2" / "m.db";
        makeWalWithCommitsInLog(sourceMain);
        writeFile(fs::path(seabass::pathToUtf8(sourceMain) + "-journal"), "", 1'700'000'000);
        const std::string backupWal = readFile(fs::path(seabass::pathToUtf8(sourceMain) + "-wal"));
        assert(!backupWal.empty());
        const fs::path zip = dir / "BOTH.zip";
        assert(seabass::application::BackupStick::execute(backupOptionsFor(source, zip)).status
               == seabass::application::BackupOutcomeStatus::Complete);
        const fs::path target = dir / "target";
        makeCheckpointedWalStick(target);
        const fs::path main = target / "Engine Library" / "Database2" / "m.db";
        const auto summary = overlayRestore(zip, target);
        const fs::path wal(seabass::pathToUtf8(main) + "-wal");
        const fs::path journal(seabass::pathToUtf8(main) + "-journal");
        const bool ok = summary.writeErrors.empty() && fs::exists(journal) && fs::file_size(journal) == 0
                        && fs::exists(wal) && readFile(wal) == backupWal
                        && !fs::exists(seabass::pathToUtf8(wal) + ".seabass-restore-tmp");
        if (!ok) {
            std::cerr << "case 53: -journal there " << fs::exists(journal) << ", -wal is the backup's "
                      << (fs::exists(wal) && readFile(wal) == backupWal) << "; errors:";
            for (const std::string &e : summary.writeErrors) {
                std::cerr << " " << e;
            }
            std::cerr << "\n";
        }
        assert(ok);
        std::cout << "case 53 (#511: a backup with an empty -journal and a -wal is restored whole) OK\n";
    }

    return 0;
}
