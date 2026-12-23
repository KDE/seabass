// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/undo_fingerprint.hpp"

#include <sqlite3.h>

#include <fstream>
#include <string_view>

namespace seabass::infrastructure::undo_fingerprint_detail
{

// A plain SQLite database's journal mode and page size, as SQLite says
// them, opened immutable: nothing is written beside it, no -shm made.
// Empty mode when it is not a plain SQLite database or cannot be asked.

DatabaseMode askDatabaseMode(const std::filesystem::path &file)
{
    DatabaseMode mode;
    {
        std::ifstream in(file, std::ios::binary);
        char magic[16] = {};
        if (!in.read(magic, sizeof magic) || std::string_view(magic, 16) != std::string_view("SQLite format 3\0", 16)) {
            return mode;  // not a database, or an encrypted one
        }
    }
    // Read-only without locks: SQLite writes nothing beside the file then
    // (measured: no -journal, -wal or -shm). It answers "delete" (or the
    // rollback mode it is in) for a rollback database, and will not open a
    // WAL database at all, as WAL needs the -shm: that, and any other
    // failure, leaves the mode unknown and the file read whole. Not
    // "immutable": opened so, SQLite answers "delete" for a WAL database
    // too. Not a plain read-only open: that makes a -wal and a -shm beside
    // a WAL database and leaves them.
    const std::string generic = pathToGenericUtf8(file);
    // "file:/C:/..." on Windows, "file:/..." elsewhere.
    std::string uri = generic.starts_with('/') ? "file:" : "file:/";
    for (const char c : generic) {
        // The characters a URI path must not hold as they are.
        if (c == '?' || c == '#' || c == '%') {
            static const char *hex = "0123456789ABCDEF";
            uri += '%';
            uri += hex[(static_cast<unsigned char>(c) >> 4) & 0xF];
            uri += hex[static_cast<unsigned char>(c) & 0xF];
        } else {
            uri += c;
        }
    }
    uri += "?mode=ro&nolock=1";
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK) {
        const auto ask = [db](const char *sql) {
            std::string out;
            sqlite3_stmt *statement = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW) {
                const unsigned char *text = sqlite3_column_text(statement, 0);
                out = text ? reinterpret_cast<const char *>(text) : "";
            }
            sqlite3_finalize(statement);
            return out;
        };
        mode.journalMode = ask("PRAGMA journal_mode;");
        const std::string pageSize = ask("PRAGMA page_size;");
        try {
            mode.pageSize = pageSize.empty() ? 0 : std::stoull(pageSize);
        } catch (const std::exception &) {
            mode.pageSize = 0;
        }
    }
    sqlite3_close(db);
    return mode;
}

}  // namespace seabass::infrastructure::undo_fingerprint_detail
