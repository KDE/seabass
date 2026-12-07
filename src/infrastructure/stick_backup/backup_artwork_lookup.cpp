// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/backup_artwork_lookup.hpp"

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_sqlite.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/scratch_dir_guard.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/system/process_liveness.hpp"

#include <sqlite3.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <unordered_map>

namespace seabass::infrastructure::stick_backup
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *FolderPrefix = "rescue-";

// Takes a number and the dash after it (or the end) off the front of `text`.
template<typename Number>
bool takeNumber(std::string &text, Number &number, bool last)
{
    const std::size_t digits = text.find_first_not_of("0123456789");
    const std::size_t length = digits == std::string::npos ? text.size() : digits;
    if (length == 0 || last != (digits == std::string::npos) || (!last && text[length] != '-')) {
        return false;
    }
    try {
        number = static_cast<Number>(std::stoull(text.substr(0, length)));
    } catch (const std::exception &) {
        return false;
    }
    text.erase(0, last ? length : length + 1);
    return true;
}

bool ownerIsGone(const std::string &folderName)
{
    const std::string prefix = FolderPrefix;
    if (folderName.rfind(prefix, 0) != 0) {
        return false;
    }
    std::string rest = folderName.substr(prefix.size());
    std::int64_t pid = 0;
    std::uint64_t startId = 0;
    std::uint64_t serial = 0;
    return takeNumber(rest, pid, false) && takeNumber(rest, startId, false) && takeNumber(rest, serial, true)
        && !system::isProcessAlive(pid, startId);
}

fs::path makeRescueFolder()
{
    const fs::path parent = rescueFolder();
    fs::create_directories(parent);
    return makeOwnFolder(parent, FolderPrefix);
}

// Whether a .zip that could not be searched is a stick backup, rather than
// any other zip in the folder: by its manifest, or, with its end torn off,
// by the header Zip64Writer begins every archive with. One that cannot be
// read at all may be one.
bool looksLikeStickBackup(const fs::path &archive)
{
    try {
        const PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        std::array<std::byte, zip::LocalFileHeaderSize> head;
        if (file.size() < head.size()) {
            return false;
        }
        try {
            if (Zip64Reader::open(file).findEntry(ManifestEntryName)) {
                return true;
            }
        } catch (const ArchiveFormatError &) {
            // No end to find the manifest by.
        }
        file.readAt(0, head);
        const std::uint16_t flags = zip::readU16(head, 6);
        // The extra field: the time, and for a file the ZIP64 sizes.
        const bool isFile = (flags & zip::FlagDataDescriptor) != 0;
        return zip::readU32(head, 0) == zip::LocalFileHeaderSignature && zip::readU16(head, 4) == zip::VersionNeeded
            && (flags & ~zip::FlagDataDescriptor) == zip::FlagUtf8Names && zip::readU32(head, 14) == 0
            && zip::readU32(head, 18) == 0 && zip::readU32(head, 22) == 0 && zip::readU16(head, 28) == (isFile ? 29 : 9);
    } catch (const std::exception &) {
        return true;
    }
}

std::string megabytes(std::uint64_t bytes)
{
    return std::to_string((bytes + (1u << 20) - 1) >> 20) + " MB";
}

struct CloseDatabase
{
    void operator()(sqlite3 *handle) const { sqlite3_close(handle); }
};
using Database = std::unique_ptr<sqlite3, CloseDatabase>;

struct FinalizeStatement
{
    void operator()(sqlite3_stmt *statement) const { sqlite3_finalize(statement); }
};
using Statement = std::unique_ptr<sqlite3_stmt, FinalizeStatement>;

Database openDatabase(const fs::path &file, int flags)
{
    sqlite3 *handle = nullptr;
    const int rc = sqlite3_open_v2(pathToUtf8(file).c_str(), &handle, flags, nullptr);
    Database database(handle);
    if (rc != SQLITE_OK) {
        throw std::runtime_error(std::string("could not open a database: ") + sqlite3_errstr(rc));
    }
    return database;
}

Statement prepare(sqlite3 *handle, const std::string &sql)
{
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(handle));
    }
    return Statement(statement);
}

void execute(sqlite3 *handle, const char *sql)
{
    if (sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(handle));
    }
}

// The next row of a query: false at its end, an error thrown.
bool nextRow(sqlite3_stmt *statement)
{
    const int step = sqlite3_step(statement);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(sqlite3_db_handle(statement)));
    }
    return step == SQLITE_ROW;
}

void bindText(sqlite3_stmt *statement, int at, const std::string &text)
{
    sqlite3_bind_text(statement, at, text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
}

std::string columnBytes(sqlite3_stmt *statement, int column)
{
    // The pointer first: sqlite3_column_bytes() is the size of what it gave.
    const void *data = sqlite3_column_blob(statement, column);
    const int size = sqlite3_column_bytes(statement, column);
    return data == nullptr ? std::string() : std::string(static_cast<const char *>(data), static_cast<size_t>(size));
}

// Streams the entry into `folder`. Throws at the first piece that cannot be
// read or written.
fs::path extractDatabase(const fs::path &archive, const Zip64Reader &reader, std::size_t entry, const fs::path &folder)
{
    // Twice: where the covers are in its rows, the index grows as large.
    const std::uint64_t needed = 2 * reader.entries().at(entry).size + RescueSpaceMargin;
    // One that cannot be measured is tried: a write that fails says so.
    const auto available = backup::availableBytes(folder);
    if (available && *available < needed) {
        throw std::runtime_error("not enough free space in " + pathToUtf8(rescueFolder()) + " to read its library: needs "
                                 + megabytes(needed) + ", " + std::to_string(*available >> 20) + " MB free");
    }
    const auto &hook = rescueExtractHookForTesting();
    const fs::path database = folder / "m.db";
    std::ofstream out(database, std::ios::binary);
    const auto checkWritten = [&out] {
        if (!out) {
            throw std::runtime_error("could not write its library to " + pathToUtf8(rescueFolder()));
        }
    };
    checkWritten();
    reader.readEntry(entry, [&](std::span<const std::byte> piece) {
        if (hook) {
            hook({archive, database, piece.size(), false});
        }
        out.write(reinterpret_cast<const char *>(piece.data()), static_cast<std::streamsize>(piece.size()));
        checkWritten();
    });
    out.close();
    checkWritten();
    // As beside a read copy: macOS's SQLite opens no WAL-mode database
    // read-only without one (database_read_copy.hpp).
    if (isWalModeSqlite(database)) {
        std::ofstream(folder / "m.db-wal", std::ios::binary);
    }
    if (hook) {
        hook({archive, database, 0, true});
    }
    return database;
}

}  // namespace

// What the backed-up libraries say about covers: for each archive and
// track path, the name of an artwork file, or the image itself where an
// older library keeps it in the row. On disk, so its size costs no memory.
// An image is kept only for a path no earlier archive gave one for, since
// the search ends there: N backups of one stick keep its covers once.
class BackupArtworkLookup::Index
{
public:
    struct Cover
    {
        std::string bytes;  // the image itself, when the library keeps it in the database
        std::string name;   // otherwise the artwork file to look for
    };

    Index()
        : m_folder(makeRescueFolder())
        , m_database(openDatabase(m_folder.path / "index.db", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE))
    {
        execute(m_database.get(),
                "PRAGMA synchronous=OFF;"
                "CREATE TABLE image (id INTEGER PRIMARY KEY, bytes BLOB);"
                "CREATE TABLE cover (path TEXT, archive INTEGER, name TEXT, image INTEGER,"
                " PRIMARY KEY (path, archive)) WITHOUT ROWID;");
    }

    // Takes in the library in `file`. When reading it fails part way, what
    // was read stays and the error is thrown.
    void add(std::size_t archive, const fs::path &file)
    {
        const Database library = openDatabase(file, SQLITE_OPEN_READONLY);
        // A schema without the image column keeps no covers in the database.
        const bool hasImages = engine::hasColumn(library.get(), "AlbumArt", "albumArt");
        // CROSS JOIN: tracks outside, in rowid order, so nothing is sorted.
        const Statement rows = prepare(library.get(),
                                       std::string("SELECT t.path, a.id, a.hash, ") + (hasImages ? "a.albumArt" : "NULL")
                                           + " FROM Track t CROSS JOIN AlbumArt a ON a.id = t.albumArtId"
                                             " WHERE t.path IS NOT NULL ORDER BY t.id;");
        execute(m_database.get(), "BEGIN;");
        std::exception_ptr readError;
        try {
            addRows(archive, rows.get(), readError);
            execute(m_database.get(), "COMMIT;");
        } catch (const std::exception &) {
            // Fails when SQLite has rolled back by itself (a full disk).
            sqlite3_exec(m_database.get(), "ROLLBACK;", nullptr, nullptr, nullptr);
            throw;
        }
        if (readError) {
            std::rethrow_exception(readError);
        }
    }

    Cover find(std::size_t archive, const std::string &enginePath) const
    {
        const Statement query = prepare(m_database.get(),
                                        "SELECT c.name, i.bytes FROM cover c LEFT JOIN image i ON i.id = c.image"
                                        " WHERE c.path = ? AND c.archive = ?;");
        bindText(query.get(), 1, enginePath);
        sqlite3_bind_int64(query.get(), 2, static_cast<sqlite3_int64>(archive));
        Cover cover;
        if (nextRow(query.get())) {
            cover.name = columnBytes(query.get(), 0);
            cover.bytes = columnBytes(query.get(), 1);
        }
        return cover;
    }

private:
    void addRows(std::size_t archive, sqlite3_stmt *rows, std::exception_ptr &readError)
    {
        const Statement answered =
            prepare(m_database.get(), "SELECT 1 FROM cover WHERE path = ? AND image IS NOT NULL;");
        const Statement addImage = prepare(m_database.get(), "INSERT INTO image (bytes) VALUES (?);");
        const Statement addCover =
            prepare(m_database.get(), "INSERT OR IGNORE INTO cover (path, archive, name, image) VALUES (?, ?, ?, ?);");
        // This library's AlbumArt rows already seen, and the image each
        // became: an album's tracks share one. 0: no image in the row.
        std::unordered_map<std::int64_t, std::int64_t> imageOfRow;
        for (;;) {
            try {
                if (!nextRow(rows)) {
                    return;
                }
            } catch (const std::exception &) {
                readError = std::current_exception();
                return;
            }
            const std::string path = columnBytes(rows, 0);
            sqlite3_reset(answered.get());
            bindText(answered.get(), 1, path);
            if (nextRow(answered.get())) {
                continue;
            }
            const auto [image, isNew] = imageOfRow.try_emplace(sqlite3_column_int64(rows, 1), 0);
            if (isNew) {
                // An older library keeps the image in the row; the hash
                // beside it is text and names no file.
                const std::string bytes = columnBytes(rows, 3);
                if (!engine::extensionForImage(bytes).empty()) {
                    sqlite3_reset(addImage.get());
                    sqlite3_bind_blob(addImage.get(), 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_STATIC);
                    nextRow(addImage.get());
                    sqlite3_clear_bindings(addImage.get());
                    image->second = sqlite3_last_insert_rowid(m_database.get());
                }
            }
            std::string name;
            if (image->second == 0 && sqlite3_column_type(rows, 2) == SQLITE_BLOB) {
                const std::string hash = columnBytes(rows, 2);
                if (hash.size() == 20) {
                    name = engine::artworkFileName(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(hash.data()), 20));
                }
            }
            if (image->second == 0 && name.empty()) {
                continue;
            }
            sqlite3_reset(addCover.get());
            bindText(addCover.get(), 1, path);
            sqlite3_bind_int64(addCover.get(), 2, static_cast<sqlite3_int64>(archive));
            bindText(addCover.get(), 3, name);
            if (image->second == 0) {
                sqlite3_bind_null(addCover.get(), 4);
            } else {
                sqlite3_bind_int64(addCover.get(), 4, image->second);
            }
            nextRow(addCover.get());
        }
    }

    ScratchDirGuard m_folder;  // outlives the open database in it
    Database m_database;
};

fs::path rescueFolder()
{
    return local::appDataDirectory() / "backup-artwork-rescue";
}

void sweepStaleRescueFolders(const LeftoverRemover &remove) noexcept
{
    try {
        removeStaleEntries(
            rescueFolder(), [](const fs::directory_entry &, const std::string &name) { return ownerIsGone(name); },
            remove);
    } catch (...) {
        // No app data directory to name: nothing to sweep.
    }
}

std::function<void(const RescueExtractStep &)> &rescueExtractHookForTesting()
{
    static std::function<void(const RescueExtractStep &)> hook;
    return hook;
}

BackupArtworkLookup::BackupArtworkLookup(std::vector<fs::path> archives) : m_archives(std::move(archives)) {}

BackupArtworkLookup::~BackupArtworkLookup() = default;

void BackupArtworkLookup::noteNotSearched(std::size_t archive, const std::string &reason)
{
    if (!m_noted.insert(archive).second) {
        return;
    }
    const fs::path &path = m_archives[archive];
    const bool isBackup = looksLikeStickBackup(path);
    std::cerr << "warning: artwork rescue: " << pathToUtf8(path) << " could not be searched for covers"
              << (isBackup ? ": " : ", and is no stick backup: ") << reason << "\n";
    if (isBackup) {
        m_notSearched.emplace(pathToUtf8(path.filename()), reason);
    }
}

// Extracts the archive's Engine database, takes it into the index and
// removes it again, however that ends.
void BackupArtworkLookup::readLibraryOf(std::size_t archive)
{
    try {
        const fs::path &path = m_archives[archive];
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            throw std::runtime_error("the file cannot be found");
        }
        PosixArchiveFile file(path, PosixArchiveFile::OpenMode::ReadOnly);
        const Zip64Reader reader = Zip64Reader::open(file);
        const auto entry = reader.findEntry("Engine Library/Database2/m.db");
        if (!entry) {
            return;  // a backup without an Engine library
        }
        if (!m_index) {
            m_index = std::make_unique<Index>();
        }
        // The folder whole: SQLite leaves a -wal and -shm beside a
        // WAL-mode database.
        const ScratchDirGuard folder(makeRescueFolder());
        m_index->add(archive, extractDatabase(path, reader, *entry, folder.path));
    } catch (const std::exception &e) {
        noteNotSearched(archive, e.what());
    }
}

std::string BackupArtworkLookup::findForTrack(const std::string &trackPath)
{
    if (trackPath.empty()) {
        return {};
    }
    // Engine stores the path relative to its own library directory, one
    // level inside the stick root the archive paths start at.
    const std::string enginePath = "../" + trackPath;
    for (std::size_t archive = 0; archive < m_archives.size(); ++archive) {
        if (archive == m_librariesRead) {
            ++m_librariesRead;
            readLibraryOf(archive);
        }
        if (!m_index) {
            continue;
        }
        Index::Cover cover;
        try {
            cover = m_index->find(archive, enginePath);
        } catch (const std::exception &e) {
            noteNotSearched(archive, e.what());
            continue;
        }
        if (!cover.bytes.empty()) {
            return cover.bytes;
        }
        std::string bytes = find(cover.name);
        if (!bytes.empty()) {
            return bytes;
        }
    }
    return {};
}

std::string BackupArtworkLookup::readArtworkFile(std::size_t archive, const std::string &name)
{
    std::error_code ec;
    if (!fs::is_regular_file(m_archives[archive], ec)) {
        noteNotSearched(archive, "the file cannot be found");
        return {};
    }
    try {
        PosixArchiveFile file(m_archives[archive], PosixArchiveFile::OpenMode::ReadOnly);
        const Zip64Reader reader = Zip64Reader::open(file);
        for (const char *extension : {".jpg", ".jpeg", ".png"}) {
            // Archive paths are the stick's own, forward slashes and
            // all: the artwork directory sits where Engine keeps it.
            const auto entry = reader.findEntry("Engine Library/Artwork/" + name + extension);
            if (!entry) {
                continue;
            }
            std::string bytes = reader.readEntryToString(*entry);
            if (!bytes.empty()) {
                return bytes;
            }
        }
    } catch (const std::exception &e) {
        // A backup that cannot be opened is one fewer place to look, not
        // a failure of the scan that asked.
        noteNotSearched(archive, e.what());
    }
    return {};
}

std::string BackupArtworkLookup::find(const std::string &name)
{
    if (name.empty()) {
        return {};
    }
    if (const auto known = m_found.find(name); known != m_found.end()) {
        const Found &found = known->second;
        return found.archive && found.bytes.empty() ? readArtworkFile(*found.archive, name) : found.bytes;
    }
    Found found;
    std::string bytes;
    for (std::size_t archive = 0; archive < m_archives.size() && bytes.empty(); ++archive) {
        bytes = readArtworkFile(archive, name);
        if (!bytes.empty()) {
            found.archive = archive;
        }
    }
    if (m_foundBytes + bytes.size() <= FoundBytesKept) {
        m_foundBytes += bytes.size();
        found.bytes = bytes;
    }
    m_found.emplace(name, std::move(found));
    return bytes;
}

bool BackupArtworkLookup::has(const std::string &name)
{
    return !find(name).empty();
}

}  // namespace seabass::infrastructure::stick_backup
