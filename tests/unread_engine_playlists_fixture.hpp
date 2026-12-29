// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// An Engine library whose tracks and playlists read and the songs in the
// playlists do not (#643): the first page of m.db's PlaylistEntity is not one
// SQLite knows. For a copy of a library in a test's scratch folder.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <sqlite3.h>

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

class UnreadEnginePlaylists
{
public:
    // Ends the test where m.db is not left as said above.
    // With `namesToo` the playlists themselves do not read either.
    explicit UnreadEnginePlaylists(const std::string &mdb, bool namesToo = false)
        : m_file(mdb)
        , m_table(namesToo ? "Playlist" : "PlaylistEntity")
        , m_rows(namesToo ? "SELECT count(title) FROM Playlist NOT INDEXED" : "SELECT count(nextEntityId) FROM PlaylistEntity NOT INDEXED")
    {
        const std::int64_t pageSize = number("PRAGMA page_size");
        const std::int64_t page = number("SELECT rootpage FROM sqlite_master WHERE type = 'table' AND name = '" + m_table + "'");
        require(pageSize > 0 && page > 1, "the table has a page of its own");
        require(number(m_rows) > 0, "and rows in it");
        m_at = (page - 1) * pageSize;
        m_whole.resize(static_cast<std::size_t>(pageSize));
        std::fstream db(pathFromUtf8(m_file), std::ios::in | std::ios::out | std::ios::binary);
        db.seekg(m_at);
        db.read(m_whole.data(), static_cast<std::streamsize>(m_whole.size()));
        db.seekp(m_at);
        const std::string damaged(m_whole.size(), '\xff');
        db.write(damaged.data(), static_cast<std::streamsize>(damaged.size()));
        db.close();
        require(!db.fail(), "the page is written");
        require(number(m_rows) < 0, "the table does not read any more");
        require(namesToo || number("SELECT count(title) FROM Playlist") > 0, "the playlists do");
        require(number("SELECT count(title) FROM Track") > 0, "and so do the tracks");
    }

    void putBack()
    {
        std::fstream db(pathFromUtf8(m_file), std::ios::in | std::ios::out | std::ios::binary);
        db.seekp(m_at);
        db.write(m_whole.data(), static_cast<std::streamsize>(m_whole.size()));
        db.close();
        require(!db.fail() && number(m_rows) > 0, "the page is put back");
    }

private:
    static void require(bool ok, const char *what)
    {
        if (!ok) {
            std::cerr << "FAIL: unread Engine playlists: not so: " << what << std::endl;
            std::exit(1);
        }
    }

    // -1 where it does not read.
    std::int64_t number(const std::string &sql) const
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *stmt = nullptr;
        std::int64_t value = -1;
        if (sqlite3_open_v2(m_file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return value;
    }

    std::string m_file;
    std::string m_table;
    std::string m_rows;
    std::int64_t m_at = 0;
    std::string m_whole;
};

}  // namespace seabass::testing
