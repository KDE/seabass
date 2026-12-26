// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/archive_vacuum.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <cstring>
#include <fstream>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/entry_holds_bytes.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_stats.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace fs = std::filesystem;

using hashing::Sha256;

namespace
{

constexpr char SqliteMagic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f', 'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};

std::uint16_t bigEndian16(const std::byte *p)
{
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | static_cast<std::uint16_t>(p[1]));
}

std::uint32_t bigEndian32(const std::byte *p)
{
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
        | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

// Streams a file on disk into an archive entry. A file that will not open
// or a read that fails throws: a short read must never pass for the end of
// the file, or a truncated database is packed as if it were whole.
class FileEntrySource : public EntrySource
{
public:
    explicit FileEntrySource(const fs::path &path) : m_in(path, std::ios::binary)
    {
        if (!m_in.is_open()) {
            throw ArchiveFormatError("could not open the vacuumed database to pack it");
        }
    }
    std::size_t read(std::span<std::byte> out) override
    {
        if (m_in.eof()) {
            return 0;
        }
        m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        if (m_in.bad() || (m_in.fail() && !m_in.eof())) {
            throw ArchiveFormatError("could not read the vacuumed database to pack it");
        }
        return static_cast<std::size_t>(m_in.gcount());
    }

private:
    std::ifstream m_in;
};

// A file's size and SHA-256, read once, start to end. Throws on any read
// error.
struct FileDigest
{
    std::uint64_t size = 0;
    hashing::Sha256Digest sha256{};
};

FileDigest digestFile(const fs::path &path)
{
    FileEntrySource in(path);
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec) {
        throw ArchiveFormatError("could not find the size of the vacuumed database to pack it");
    }
    const auto &stopsAt = readStopsAtForTesting();
    const std::optional<std::size_t> stop = stopsAt ? stopsAt(pathToUtf8(path)) : std::nullopt;
    Sha256 sha;
    FileDigest digest;
    std::vector<std::byte> chunk(1u << 20);
    for (;;) {
        std::size_t got = in.read(chunk);
        if (stop && digest.size + got > *stop) {
            got = *stop > digest.size ? static_cast<std::size_t>(*stop - digest.size) : 0;
        }
        if (got == 0) {
            break;
        }
        sha.update(std::span<const std::byte>(chunk.data(), got));
        digest.size += got;
    }
    // Part of it would be packed, and named, as the whole (#296): a read
    // that stops early looks like the end of the file to the stream.
    if (digest.size != size) {
        throw ArchiveFormatError("could not read the whole vacuumed database to pack it: "
                                 + std::to_string(digest.size) + " of its " + std::to_string(size) + " bytes came");
    }
    digest.sha256 = sha.finish();
    return digest;
}

// The first 100 bytes of a file, or fewer when it is shorter.
std::vector<std::byte> readHeader(const fs::path &path)
{
    std::vector<std::byte> header(100);
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char *>(header.data()), static_cast<std::streamsize>(header.size()));
    header.resize(static_cast<std::size_t>(in.gcount()));
    return header;
}

// Bytes 18 and 19 of a SQLite header: the write and read format versions,
// 1 for a rollback-journal database and 2 for a WAL one.
bool headerSaysWal(const std::vector<std::byte> &header)
{
    return header.size() >= 20 && header[18] == std::byte{2} && header[19] == std::byte{2};
}

bool isSidecarNameOf(std::string_view name, std::string_view mainName)
{
    for (const std::string_view suffix : {std::string_view("-wal"), std::string_view("-journal")}) {
        if (name.size() == mainName.size() + suffix.size() && name.substr(0, mainName.size()) == mainName
            && name.substr(mainName.size()) == suffix) {
            return true;
        }
    }
    return false;
}

bool endsWith(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// A sidecar is never a database main, whatever its bytes say.
bool isSidecarName(std::string_view name)
{
    return endsWith(name, "-wal") || endsWith(name, "-journal") || endsWith(name, "-shm");
}

// Whether any member of the database set whose main entry is `mainName`
// (the main file, its -wal or its -journal) was salvaged: read short off a
// damaged stick. Such a set is never vacuumed: folding a short log into
// the main file would make the backup's copy look whole, and the restore
// that protects the stick's whole copy of the set from a part of it would
// no longer know to.
bool setHasSalvagedMember(std::string_view mainName, const std::unordered_set<std::string> &salvaged)
{
    const std::string main(mainName);
    return salvaged.count(main) != 0 || salvaged.count(main + "-wal") != 0 || salvaged.count(main + "-journal") != 0;
}

std::unordered_set<std::string> salvagedRows(const BackupManifest &manifest)
{
    std::unordered_set<std::string> salvaged;
    for (const ManifestRow &row : manifest.rows) {
        if (row.salvagedFromSize > 0) {
            salvaged.insert(row.path);
        }
    }
    return salvaged;
}

// A SQL string literal: single quotes doubled.
std::string sqlQuote(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 2);
    for (const char c : text) {
        if (c == '\'') {
            out += "''";
        } else {
            out += c;
        }
    }
    return out;
}

// A SQL identifier: double quotes doubled.
std::string sqlQuoteIdentifier(std::string_view text)
{
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

[[noreturn]] void throwSqlite(sqlite3 *db, const std::string &what)
{
    throw ArchiveFormatError(what + ": " + (db ? sqlite3_errmsg(db) : "out of memory"));
}

sqlite3 *openChecked(const fs::path &path, const std::string &what, int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(path).c_str(), &db, flags, nullptr) != SQLITE_OK) {
        std::string message = db ? sqlite3_errmsg(db) : "out of memory";
        sqlite3_close(db);
        throw ArchiveFormatError(what + ": " + message);
    }
    return db;
}

void closeChecked(sqlite3 *db, const std::string &what)
{
    if (sqlite3_close(db) != SQLITE_OK) {
        throw ArchiveFormatError(what + ": could not close the database");
    }
}

void execChecked(sqlite3 *db, const std::string &sql, const std::string &what)
{
    char *error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        std::string message = error ? error : "unknown error";
        sqlite3_free(error);
        throw ArchiveFormatError(what + ": " + message);
    }
}

// Runs a query that returns exactly one row with one text column.
std::string querySingleText(sqlite3 *db, const std::string &sql, const std::string &what)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throwSqlite(db, what);
    }
    const int rc = sqlite3_step(stmt);
    std::string value;
    if (rc == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text != nullptr) {
            value = reinterpret_cast<const char *>(text);
        }
    }
    const int finalizeRc = sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW || finalizeRc != SQLITE_OK) {
        throwSqlite(db, what);
    }
    return value;
}

// Runs a query that returns exactly one row with one integer column.
std::int64_t querySingleInt(sqlite3 *db, const std::string &sql, const std::string &what)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throwSqlite(db, what);
    }
    const int rc = sqlite3_step(stmt);
    const std::int64_t value = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
    const int finalizeRc = sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW || finalizeRc != SQLITE_OK) {
        throwSqlite(db, what);
    }
    return value;
}

// The vacuumed copy must be a whole database on its own: PRAGMA
// integrity_check must answer exactly "ok", and every table's row count
// must match the source. Anything else throws, and the old archive is
// left alone rather than replaced with a broken copy.
// Answers SQLite's progress callback: nonzero stops the statement under
// way with SQLITE_INTERRUPT once the token is cancelled.
int interruptOnCancel(void *token)
{
    return static_cast<const application::CancellationToken *>(token)->cancelled() ? 1 : 0;
}

void stopOnCancel(sqlite3 *db, const application::CancellationToken &cancel)
{
    sqlite3_progress_handler(db, 1000, interruptOnCancel, const_cast<application::CancellationToken *>(&cancel));
}

void verifyVacuumedCopy(sqlite3 *source, const fs::path &outputPath, const std::string &name,
                        const application::CancellationToken &cancel)
{
    sqlite3 *out = openChecked(outputPath, "could not open the vacuumed copy of " + name);
    // The integrity check and the row counts of a large copy take long
    // too: a cancel interrupts them as it does VACUUM INTO, and the
    // caller turns the interrupt into the cancel.
    stopOnCancel(out, cancel);
    try {
        if (vacuumVerifyHookForTesting) {
            vacuumVerifyHookForTesting(outputPath);
        }
        const std::string integrity =
            querySingleText(out, "PRAGMA integrity_check;", "integrity check on the vacuumed copy of " + name);
        if (vacuumIntegrityCheckedHookForTesting) {
            vacuumIntegrityCheckedHookForTesting(outputPath);
        }
        if (integrity != "ok") {
            throw ArchiveFormatError("the vacuumed copy of " + name + " fails its integrity check: " + integrity);
        }
        sqlite3_stmt *tables = nullptr;
        const std::string listSql =
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name;";
        if (sqlite3_prepare_v2(source, listSql.c_str(), -1, &tables, nullptr) != SQLITE_OK) {
            throwSqlite(source, "could not list the tables of " + name);
        }
        std::vector<std::string> tableNames;
        int rc = sqlite3_step(tables);
        while (rc == SQLITE_ROW) {
            const unsigned char *text = sqlite3_column_text(tables, 0);
            if (text != nullptr) {
                tableNames.push_back(reinterpret_cast<const char *>(text));
            }
            rc = sqlite3_step(tables);
        }
        const int finalizeRc = sqlite3_finalize(tables);
        if (rc != SQLITE_DONE || finalizeRc != SQLITE_OK) {
            throwSqlite(source, "could not list the tables of " + name);
        }
        for (const std::string &table : tableNames) {
            const std::string countSql = "SELECT COUNT(*) FROM " + sqlQuoteIdentifier(table) + ";";
            const std::int64_t before = querySingleInt(source, countSql, "could not count " + table + " in " + name);
            const std::int64_t after =
                querySingleInt(out, countSql, "could not count " + table + " in the vacuumed copy of " + name);
            if (before != after) {
                throw ArchiveFormatError("the vacuumed copy of " + name + " has " + std::to_string(after) + " rows in "
                                         + table + ", the source has " + std::to_string(before));
            }
        }
    } catch (...) {
        sqlite3_close(out);
        throw;
    }
    closeChecked(out, "the vacuumed copy of " + name);
}

// What vacuumDbSet() leaves for packing: the vacuumed main file, and its
// size and SHA-256 read after it was verified. Packing must reproduce both
// exactly, or the bytes changed between the check and the archive.
struct VacuumedSet
{
    fs::path path;
    FileDigest digest;
};

using RowsByEntryName = std::unordered_map<std::string, const ManifestRow *>;

// Unpacks the database set (main plus any sidecar entries) into `setDir`,
// verifying every entry's bytes against its central directory record and
// its manifest row in that same extraction pass, then compacts the set with
// VACUUM INTO and verifies the output before it is used (see
// verifyVacuumedCopy). A WAL database stays one: VACUUM INTO writes a
// rollback-journal file, so the output is switched back to WAL before it
// is checked. Throws ArchiveFormatError when any of that fails: a database
// that will not vacuum, or a vacuumed copy that is not whole, is left in
// the old archive, not replaced with a broken one. Only the vacuumed main
// file is left in `setDir`.
VacuumedSet vacuumDbSet(const Zip64Reader &source, std::size_t mainIndex, const std::vector<std::size_t> &sidecarIndices,
                        const fs::path &setDir, const RowsByEntryName &rows, const application::CancellationToken &cancel)
{
    // The set is unpacked into a folder of its own and the output written
    // beside that folder, so no entry name (an entry called vacuumed.db
    // included) can ever be the output's name.
    const fs::path inputDir = setDir / "set";
    std::error_code ec;
    fs::create_directories(inputDir, ec);
    if (ec) {
        throw ArchiveFormatError("could not create the vacuum working folder: " + ec.message());
    }
    auto extract = [&](std::size_t index) {
        const CentralEntry &entry = source.entries()[index];
        auto rowIt = rows.find(entry.name);
        if (rowIt == rows.end()) {
            throw ArchiveFormatError("entry not described by the manifest: " + entry.name);
        }
        const fs::path target = inputDir / pathFromUtf8(entry.name).filename();
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            throw ArchiveFormatError("could not unpack " + entry.name + " for vacuuming");
        }
        std::uint32_t crc = crc32(0L, Z_NULL, 0);
        Sha256 sha;
        std::uint64_t bytes = 0;
        source.readEntry(index, [&](std::span<const std::byte> piece) {
            cancel.throwIfCancelled();
            out.write(reinterpret_cast<const char *>(piece.data()), static_cast<std::streamsize>(piece.size()));
            crc = crc32(crc, reinterpret_cast<const Bytef *>(piece.data()), static_cast<uInt>(piece.size()));
            sha.update(piece);
            bytes += piece.size();
        });
        // Close before the file is used, and check the close: a buffer
        // still unflushed when SQLite opens the file is a half-written
        // database.
        out.close();
        if (!out) {
            throw ArchiveFormatError("could not unpack " + entry.name + " for vacuuming");
        }
        // Every member of the set, sidecars included: a -wal is replayed
        // into the main file by the vacuum, so a damaged one would end up
        // inside the vacuumed database with nothing left to notice it.
        if (bytes != entry.size || crc != entry.crc32) {
            throw ArchiveFormatError("entry does not match its central directory record: " + entry.name);
        }
        if (sha.finish() != rowIt->second->sha256) {
            throw ArchiveFormatError("entry does not match its manifest hash: " + entry.name);
        }
    };
    extract(mainIndex);
    for (std::size_t index : sidecarIndices) {
        extract(index);
    }
    const std::string &name = source.entries()[mainIndex].name;
    const fs::path mainPath = inputDir / pathFromUtf8(name).filename();
    const fs::path outputPath = setDir / "vacuumed.db";
    fs::remove(outputPath, ec);  // a leftover from an earlier attempt on this set
    const bool wal = headerSaysWal(readHeader(mainPath));

    // Read-only when the set has no -journal: VACUUM INTO only reads its
    // source, and a read-only connection never checkpoints a -wal into the
    // unpacked main file when it closes, so the working folder holds the
    // unpacked set and the vacuumed copy and nothing grows in between,
    // which is what the free-space preflight counts. A hot -journal (a
    // stick pulled mid-write, in DELETE journal mode as Engine's m.db is)
    // must be rolled back before the database can be read at all, and a
    // read-only connection cannot do that (SQLITE_READONLY): that set is
    // opened read-write. Rolling back only puts pages back into the main
    // file, so it does not grow past the set either.
    bool hasJournal = false;
    for (std::size_t index : sidecarIndices) {
        hasJournal = hasJournal || source.entries()[index].name == name + "-journal";
    }
    sqlite3 *db = openChecked(mainPath, "could not open the database to vacuum",
                              hasJournal ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY);
    // A cancel stops a long VACUUM INTO part-way (it returns
    // SQLITE_INTERRUPT), not only between entries: closing the window
    // waits for the run to stop.
    stopOnCancel(db, cancel);
    try {
        // VACUUM INTO writes the compacted database straight to the output
        // file; that file is the only copy of the database it builds.
        execChecked(db, "VACUUM INTO '" + sqlQuote(pathToUtf8(outputPath)) + "';", "VACUUM failed on " + name);
        cancel.throwIfCancelled();
        if (wal) {
            // VACUUM INTO writes a rollback-journal database whatever the
            // source was. Put the WAL mode back, so the restored file is
            // the kind of database the player wrote. Closing the only
            // connection removes the -wal and -shm it made.
            sqlite3 *out = openChecked(outputPath, "could not open the vacuumed copy of " + name);
            try {
                const std::string mode =
                    querySingleText(out, "PRAGMA journal_mode=WAL;", "could not put the vacuumed copy of " + name + " back in WAL mode");
                if (mode != "wal") {
                    throw ArchiveFormatError("the vacuumed copy of " + name + " stayed in " + mode + " mode, not WAL");
                }
            } catch (...) {
                sqlite3_close(out);
                throw;
            }
            closeChecked(out, "the vacuumed copy of " + name);
        }
        if (vacuumOutputHookForTesting) {
            vacuumOutputHookForTesting(outputPath);
        }
        cancel.throwIfCancelled();
        verifyVacuumedCopy(db, outputPath, name, cancel);
    } catch (...) {
        sqlite3_close(db);
        // An interrupted VACUUM INTO is a cancel, not a broken database.
        cancel.throwIfCancelled();
        throw;
    }
    closeChecked(db, "the database being vacuumed");
    if (vacuumSourceClosedHookForTesting) {
        vacuumSourceClosedHookForTesting(mainPath);
    }
    cancel.throwIfCancelled();
    // The output must still say what the source said: WAL stays WAL.
    if (headerSaysWal(readHeader(outputPath)) != wal) {
        throw ArchiveFormatError("the vacuumed copy of " + name + " lost the source's journal mode");
    }

    // Closing the last connection folds a WAL output's log into it and
    // removes the log; one still holding bytes would be content the packed
    // main file does not have.
    {
        fs::path outputWal = outputPath;
        outputWal += "-wal";
        if (entryHoldsBytes(outputWal)) {
            throw ArchiveFormatError("the vacuumed copy of " + name + " still has a log beside it");
        }
    }

    // The unpacked set must not go back into the archive: the vacuumed
    // output stands alone.
    const auto inputRemoval = infrastructure::removeTree(inputDir, setDir);
    if (!inputRemoval.ok()) {
        throw ArchiveFormatError("could not remove the unpacked copy of " + name + ": " + inputRemoval.why()
                                 + ". The backup is unchanged; delete " + pathToUtf8(setDir) + " yourself and vacuum again");
    }
    for (const auto &entry : fs::directory_iterator(setDir, ec)) {
        if (entry.path() != outputPath) {
            const auto removal = infrastructure::removeTree(entry.path(), setDir);
            if (!removal.ok()) {
                throw ArchiveFormatError("could not remove " + pathToUtf8(entry.path()) + " beside the vacuumed copy of "
                                         + name + ": " + removal.why() + ". The backup is unchanged; delete "
                                         + pathToUtf8(setDir) + " yourself and vacuum again");
            }
        }
    }
    // Read once more, after every check: packing must reproduce exactly
    // these bytes.
    return VacuumedSet{outputPath, digestFile(outputPath)};
}

}  // namespace

SqliteHeaderStats sqliteHeaderStats(std::span<const std::byte> header)
{
    SqliteHeaderStats stats;
    if (header.size() < 100 || std::memcmp(header.data(), SqliteMagic, sizeof SqliteMagic) != 0) {
        return stats;
    }
    stats.isSqlite = true;
    stats.pageSize = bigEndian16(header.data() + 16);
    if (stats.pageSize == 1) {
        stats.pageSize = 65536;
    }
    stats.freelistPages = bigEndian32(header.data() + 36);
    stats.freeBytes = static_cast<std::uint64_t>(stats.freelistPages) * stats.pageSize;
    return stats;
}

VacuumSpaceReport vacuumableSpace(const Zip64Reader &reader, const BackupManifest &manifest)
{
    VacuumSpaceReport report;
    report.archiveBytes = reader.layout().fileSize;
    DeadSpaceReport dead = deadSpace(reader);
    report.deadBytes = dead.deadBytes;
    const std::unordered_set<std::string> salvaged = salvagedRows(manifest);
    std::vector<std::byte> header(100);
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        // Only database main files are probed: reading a header per entry
        // of every backup on every listing is what this avoids.
        if (entry.isDirectory || isArchiveMetadataEntry(entry.name) || isSidecarName(entry.name)
            || !endsWith(entry.name, ".db")) {
            continue;
        }
        if (setHasSalvagedMember(entry.name, salvaged)) {
            continue;  // vacuumArchive() copies the set as it stands, not vacuumed
        }
        // A short read (an empty or non-stored entry) leaves the header
        // unread: not a database main, whatever an earlier entry left in
        // the buffer.
        if (reader.readEntryData(i, header) < header.size()) {
            continue;
        }
        SqliteHeaderStats stats = sqliteHeaderStats(header);
        if (stats.isSqlite && stats.freeBytes > 0) {
            // A database cannot hold more free space than it has bytes.
            const std::uint64_t freeBytes = std::min<std::uint64_t>(stats.freeBytes, entry.size);
            report.sqliteFreeBytes += freeBytes;
            report.databases.emplace_back(entry.name, freeBytes);
        }
    }
    report.reclaimableBytes = report.deadBytes + report.sqliteFreeBytes;
    report.suggested = report.reclaimableBytes > 0;
    return report;
}

VacuumResult vacuumArchive(const Zip64Reader &source, const BackupManifest &manifest, ArchiveFile &destination,
                           const fs::path &workDir, application::CancellationToken cancel,
                           const std::function<void(std::uint64_t, std::uint64_t)> &progress)
{
    if (destination.size() != 0) {
        throw ArchiveFormatError("vacuum destination is not empty");
    }
    VacuumResult result;
    result.bytesBefore = source.layout().fileSize;

    std::unordered_map<std::string, const ManifestRow *> rows;
    rows.reserve(manifest.rows.size());
    for (const ManifestRow &row : manifest.rows) {
        rows.emplace(row.kind == ManifestRow::Kind::Directory ? row.path + "/" : row.path, &row);
    }

    const std::unordered_set<std::string> salvaged = salvagedRows(manifest);
    // Which entries are database main files, by their header magic (a -wal
    // or -journal does not carry it, so sidecars never match). A database
    // set with any member row salvaged short is not vacuumed, and neither is
    // one with no free pages and no sidecar to fold in: it is already as
    // small as VACUUM makes it, so it is copied as it stands and its row,
    // stick-side stat included, comes through unchanged.
    std::vector<std::byte> header(100);
    std::vector<std::size_t> dbMains;
    for (std::size_t i = 0; i < source.entries().size(); ++i) {
        const CentralEntry &entry = source.entries()[i];
        if (entry.isDirectory || isArchiveMetadataEntry(entry.name) || entry.name == ManifestEntryName
            || isSidecarName(entry.name) || !endsWith(entry.name, ".db")) {
            continue;
        }
        // A short read (an empty or non-stored entry) leaves the header
        // unread: not a database main, whatever an earlier entry left in
        // the buffer.
        if (source.readEntryData(i, header) < header.size()) {
            continue;
        }
        const SqliteHeaderStats stats = sqliteHeaderStats(header);
        if (!stats.isSqlite) {
            continue;
        }
        if (setHasSalvagedMember(entry.name, salvaged)) {
            continue;
        }
        if (stats.freelistPages == 0 && !source.findEntry(entry.name + "-wal")
            && !source.findEntry(entry.name + "-journal")) {
            continue;
        }
        dbMains.push_back(i);
    }
    std::unordered_set<std::string> vacuumedMains;
    std::unordered_set<std::string> droppedSidecars;
    for (std::size_t i : dbMains) {
        const std::string &name = source.entries()[i].name;
        vacuumedMains.insert(name);
        droppedSidecars.insert(name + "-wal");
        droppedSidecars.insert(name + "-journal");
    }

    std::uint64_t totalBytes = 0;
    for (const CentralEntry &entry : source.entries()) {
        if (entry.name != ManifestEntryName && !entry.isDirectory && !droppedSidecars.count(entry.name)) {
            totalBytes += entry.size;
        }
    }

    BackupManifest updated = manifest;
    updated.rows.clear();

    Zip64Writer writer(destination, {});
    std::uint64_t copied = 0;
    // A cancel is noticed inside an entry too, between its pieces: a large
    // track is not copied to its end first. What was written so far is in
    // the destination, which the caller discards.
    try {
        for (std::size_t i = 0; i < source.entries().size(); ++i) {
            const CentralEntry &entry = source.entries()[i];
            if (entry.name == ManifestEntryName) {
                continue;
            }
            if (cancel.cancelled()) {
                result.cancelled = true;
                return result;
            }
            if (droppedSidecars.count(entry.name)) {
                continue;  // the vacuumed main file replaces the whole set
            }
            if (isArchiveMetadataEntry(entry.name)) {
                Zip64Writer::EntrySink copy = writer.beginFile(entry.name, entry.mtimeUnix);
                source.readEntry(i, [&](std::span<const std::byte> piece) {
                    cancel.throwIfCancelled();
                    copy.write(piece);
                });
                const CentralEntry carried = copy.finish();
                if (carried.size != entry.size || carried.crc32 != entry.crc32) {
                    throw ArchiveFormatError("entry does not match its central directory record: " + entry.name);
                }
                copied += carried.size;
                if (progress) {
                    progress(copied, totalBytes);
                }
                ++result.entries;
                continue;
            }
            auto rowIt = rows.find(entry.name);
            if (rowIt == rows.end()) {
                throw ArchiveFormatError("entry not described by the manifest: " + entry.name);
            }
            const ManifestRow *row = rowIt->second;
            if (entry.isDirectory) {
                writer.addDirectory(entry.name, entry.mtimeUnix);
                updated.rows.push_back(*row);
                ++result.entries;
                continue;
            }
            if (vacuumedMains.count(entry.name)) {
                std::vector<std::size_t> sidecars;
                for (std::size_t j = 0; j < source.entries().size(); ++j) {
                    if (j != i && droppedSidecars.count(source.entries()[j].name)
                        && isSidecarNameOf(source.entries()[j].name, entry.name)) {
                        sidecars.push_back(j);
                    }
                }
                const fs::path setDir = workDir / ("set-" + std::to_string(i));
                // Unpacks, verifies the source bytes against the manifest and
                // compacts: any failure throws before this entry is written.
                const VacuumedSet vacuumed = vacuumDbSet(source, i, sidecars, setDir, rows, cancel);
                if (vacuumBeforePackHookForTesting) {
                    vacuumBeforePackHookForTesting(vacuumed.path);
                }
                const std::uint64_t sizeBefore = entry.size;

                Zip64Writer::EntrySink sink = writer.beginFile(entry.name, entry.mtimeUnix);
                {
                    FileEntrySource fileSource(vacuumed.path);
                    std::vector<std::byte> chunk(1u << 20);
                    for (;;) {
                        if (cancel.cancelled()) {
                            result.cancelled = true;
                            return result;
                        }
                        const std::size_t got = fileSource.read(chunk);
                        if (got == 0) {
                            break;
                        }
                        sink.write(std::span<const std::byte>(chunk.data(), got));
                        if (progress) {
                            progress(copied + sink.bytesWritten(), totalBytes);
                        }
                    }
                }
                const CentralEntry written = sink.finish();
                // What went into the archive is exactly what was verified: the
                // same size and the same SHA-256 as the file read after its
                // checks. Anything else changed in between.
                if (written.size != vacuumed.digest.size || sink.sha256() != vacuumed.digest.sha256) {
                    throw ArchiveFormatError("the vacuumed copy of " + entry.name + " changed between its check and packing");
                }
                // Packed: the set's folder goes now, so the working folder never
                // holds more than the one set being vacuumed and its output.
                const auto setRemoval = infrastructure::removeTree(setDir, workDir);
                if (!setRemoval.ok()) {
                    throw ArchiveFormatError("could not remove the vacuum working folder: " + setRemoval.why()
                                             + ". The backup is unchanged; delete " + pathToUtf8(workDir)
                                             + " yourself and vacuum again");
                }
                ManifestRow updatedRow = *row;
                updatedRow.size = written.size;
                updatedRow.crc32 = written.crc32;
                updatedRow.sha256 = sink.sha256();
                updatedRow.salvagedFromSize = 0;
                // The stick-side stat of the captured database: the row's size
                // and mtime now describe the archive's rewritten bytes, and the
                // next backup's stat diff compares the stick against these, so
                // an unchanged stick database is carried, not re-captured. A
                // row an earlier vacuum rewrote already carries them: its own
                // size and mtime are the archive's, not the stick's.
                updatedRow.stickSize = row->stickSize != 0 ? row->stickSize : row->size;
                updatedRow.stickMtimeUnix = row->stickMtimeUnix != 0 ? row->stickMtimeUnix : row->mtimeUnix;
                // `extra` stays the stick-side fingerprint too: VACUUM preserves
                // the content, so the next backup's "has the library changed"
                // test still answers unchanged.
                updated.rows.push_back(updatedRow);
                copied += written.size;
                result.sqliteBytesReclaimed += sizeBefore > written.size ? sizeBefore - written.size : 0;
                ++result.databasesVacuumed;
                ++result.entries;
                continue;
            }
            Zip64Writer::EntrySink sink = writer.beginFile(entry.name, entry.mtimeUnix);
            source.readEntry(i, [&](std::span<const std::byte> piece) {
                cancel.throwIfCancelled();
                sink.write(piece);
                if (progress) {
                    progress(copied + sink.bytesWritten(), totalBytes);
                }
            });
            const CentralEntry written = sink.finish();
            if (written.size != entry.size || written.crc32 != entry.crc32) {
                throw ArchiveFormatError("entry does not match its central directory record: " + entry.name);
            }
            if (sink.sha256() != row->sha256) {
                throw ArchiveFormatError("entry does not match its manifest hash: " + entry.name);
            }
            updated.rows.push_back(*row);
            copied += written.size;
            ++result.entries;
        }
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
        return result;
    }
    // The same names, so the same mark.
    writer.finish(updated.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix, source.endComment());
    result.bytesAfter = destination.size();
    return result;
}

}  // namespace seabass::infrastructure::stick_backup
