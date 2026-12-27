// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// settleReadCopy() (database_read_copy.hpp): in its own file, because it
// needs <sqlite3.h>, which the SQLCipher side that includes that header
// cannot have beside its own declarations.

#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_settle.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

namespace
{

bool isPlainSqlite(const std::filesystem::path &db)
{
    std::ifstream in(db, std::ios::binary);
    char header[16] = {};
    return in.read(header, sizeof header) && std::string_view(header, 16) == std::string_view("SQLite format 3\0", 16);
}

}  // namespace

bool sidecarHasContent(const std::filesystem::path &sidecar)
{
    // One that cannot be read is not taken as empty (#413): it may hold
    // anything, so it counts as content.
    std::error_code ec;
    const std::filesystem::path safe = longPathSafe(sidecar);
    if (!existsAsWindowsSaysIt(safe, ec)) {
        return static_cast<bool>(ec);
    }
    // A folder in its place: Windows gives it a size of 0, without an error.
    if (std::filesystem::status(safe, ec).type() != std::filesystem::file_type::regular) {
        return true;
    }
    const std::uintmax_t size = std::filesystem::file_size(safe, ec);
    if (ec) {
        return true;
    }
    if (size == 0) {
        return false;
    }
    if (pathToUtf8(sidecar).ends_with("-journal")) {
        // A journal SQLite would roll back starts with its magic; one
        // zeroed or cut short (journal_mode PERSIST or TRUNCATE) is none.
        if (size < 8) {
            return false;
        }
        std::ifstream in(safe, std::ios::binary);
        unsigned char magic[8] = {};
        static constexpr unsigned char Hot[8] = {0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};
        if (!in || !in.read(reinterpret_cast<char *>(magic), sizeof magic)) {
            return true;
        }
        return std::equal(magic, magic + 8, Hot);
    }
    return true;
}

bool settleSidecarsInPlace(const std::filesystem::path &db, std::string &why, SettleTry *how)
{
    SettleTry tried;
    SettleTry &told = how ? *how : tried;
    told = {};
    const std::filesystem::path safe = longPathSafe(db);
    try {
        if (!isPlainSqlite(safe)) {
            onelibrary::settleEncryptedSidecars(pathToUtf8(db), how == nullptr, told.busy, told.mayHaveWritten);
        } else {
            sqlite3 *handle = nullptr;
            bool opened = false;
            bool read = false;
            const auto failed = [&](const std::string &what) {
                const std::string message = handle ? sqlite3_errmsg(handle) : "out of memory";
                told.busy = handle && (sqlite3_errcode(handle) == SQLITE_BUSY || sqlite3_errcode(handle) == SQLITE_LOCKED);
                told.mayHaveWritten = read || (opened && !told.busy);
                sqlite3_close(handle);
                return std::runtime_error(what + ": " + message);
            };
            if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
                throw failed("open");
            }
            opened = true;
            sqlite3_busy_timeout(handle, how ? 0 : 2000);
            // Alone or not at all (#418): with another program reading, a
            // checkpoint folds only the pages that reader does not need, and
            // the database without its log is then of no one moment.
            if (sqlite3_exec(handle, "PRAGMA locking_mode=EXCLUSIVE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
                throw failed("lock");
            }
            // The first read rolls back a hot journal; the checkpoint folds
            // the -wal into the database and leaves it empty, and the
            // database in its journal mode.
            if (sqlite3_exec(handle, "SELECT count(*) FROM sqlite_master;", nullptr, nullptr, nullptr) != SQLITE_OK) {
                throw failed("read");
            }
            read = true;
            sqlite3_busy_timeout(handle, 2000);
            if (sqlite3_exec(handle, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr) != SQLITE_OK) {
                throw failed("checkpoint");
            }
            if (sqlite3_close(handle) != SQLITE_OK) {
                throw std::runtime_error("close");
            }
        }
    } catch (const std::exception &e) {
        why = e.what();
        return false;
    }
    for (const char *suffix : {"-wal", "-journal"}) {
        std::filesystem::path side = db;
        side += suffix;
        if (sidecarHasContent(side)) {
            why = pathToUtf8(side.filename()) + " still holds what SQLite would replay";
            return false;
        }
    }
    return true;
}

void settleReadCopy(const std::filesystem::path &copy)
{
    if (!isPlainSqlite(copy)) {
        return;  // encrypted: read read-only by all its readers as it is
    }
    sqlite3 *handle = nullptr;
    const auto fail = [&handle, &copy](const std::string &what) {
        const std::string why = handle ? sqlite3_errmsg(handle) : "out of memory";
        sqlite3_close(handle);
        throw std::runtime_error("could not make the copy " + pathToUtf8(copy) + " one file (" + what + "): " + why);
    };
    if (sqlite3_open_v2(pathToUtf8(copy).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        fail("open");
    }
    // The first read rolls back a pending journal; the mode change folds
    // the -wal into the database and deletes it.
    if (sqlite3_exec(handle, "PRAGMA journal_mode=DELETE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        fail("journal mode");
    }
    if (sqlite3_close(handle) != SQLITE_OK) {
        handle = nullptr;
        throw std::runtime_error("could not close the copy " + pathToUtf8(copy));
    }
}

}  // namespace seabass::infrastructure
