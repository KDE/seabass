// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// settleReadCopy() (database_read_copy.hpp): in its own file, because it
// needs <sqlite3.h>, which the SQLCipher side that includes that header
// cannot have beside its own declarations.

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_settle.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/question_pace.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

namespace seabass::infrastructure
{

namespace
{

enum class Header { Plain, Other, Unread };

Header headerOf(const std::filesystem::path &db)
{
    std::ifstream in(db, std::ios::binary);
    if (!in || unreadableForTesting(pathToUtf8(db))) {
        return Header::Unread;
    }
    char header[16] = {};
    in.read(header, sizeof header);
    // Not every C++ library tells a read error by bad(): some read less.
    std::error_code ec;
    if (in.bad() || (!in && std::filesystem::file_size(db, ec) >= sizeof header)) {
        return Header::Unread;
    }
    return in && std::string_view(header, 16) == std::string_view("SQLite format 3\0", 16) ? Header::Plain : Header::Other;
}

bool isPlainSqlite(const std::filesystem::path &db)
{
    return headerOf(db) == Header::Plain;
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
        if (!in || unreadableForTesting(pathToUtf8(sidecar)) || !in.read(reinterpret_cast<char *>(magic), sizeof magic)) {
            return true;
        }
        return std::equal(magic, magic + 8, Hot);
    }
    return true;
}

// A virus scanner may have the log SQLite just emptied for a moment: what
// cannot be read then says nothing about what is in it. One held for longer
// is taken for one with content. Asked at the pace of a wait (QuestionPace,
// #541): the content every 25 ms, whether it is held every 200 ms while it
// is. Not once the 2 s are up: held or let go of, what it holds then says it.
bool sidecarStillHoldsContent(const std::filesystem::path &sidecar, const std::function<void()> &waits)
{
    QuestionPace pace;
    const std::string path = pathToUtf8(sidecar);
    const auto until = paceNow() + std::chrono::seconds(2);
    bool told = false;
    while (sidecarHasContent(sidecar)) {
        if (paceNow() >= until || !pace.held(path)) {
            // Let go of since the look, it says what is in it.
            return sidecarHasContent(sidecar);
        }
        if (waits && !told) {
            waits();
        }
        told = true;
        paceSleep(std::chrono::milliseconds(25));
    }
    return false;
}

bool settleSidecarsInPlace(const std::filesystem::path &db, std::string &why, SettleTry *how,
                           const std::function<bool()> &mayRead, const std::function<void()> &waitsForLog)
{
    SettleTry tried;
    SettleTry &told = how ? *how : tried;
    told = {};
    const std::filesystem::path safe = longPathSafe(db);
    try {
        const Header header = headerOf(safe);
        if (header == Header::Unread) {
            // Not taken for an encrypted one: SQLCipher removes the log of a
            // database it cannot read.
            told.busy = true;
            throw std::runtime_error("the database could not be read");
        }
        if (header == Header::Other) {
            onelibrary::settleEncryptedSidecars(pathToUtf8(db), how == nullptr, mayRead, told.busy, told.mayHaveWritten);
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
            if (mayRead && !mayRead()) {
                told.busy = true;
                sqlite3_close(handle);
                throw std::runtime_error("another program has it open or changed it");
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
        if (sidecarStillHoldsContent(side, waitsForLog)) {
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
