// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

namespace seabass::infrastructure
{

// A read-only connection to a WAL database that holds it shared for as long
// as it lives, and never checkpoints, not even as it closes (#514). SQLite
// checkpoints on close only under an exclusive lock: while one of these is
// there, no other connection of this process plays its -wal into the
// database as it closes, and it leaves the -wal where it is. Opened only on
// a database with a -wal: in rollback mode a reader would roll a -journal
// back into the database.
class SqliteHoldShared
{
public:
    explicit SqliteHoldShared(const std::string &database);
    ~SqliteHoldShared();
    SqliteHoldShared(const SqliteHoldShared &) = delete;
    SqliteHoldShared &operator=(const SqliteHoldShared &) = delete;
    // Empty when it holds the database; else what SQLite said.
    const std::string &error() const { return m_error; }

private:
    void *m_handle = nullptr;  // sqlite3*, kept out of this header
    std::string m_error;
};

}  // namespace seabass::infrastructure
