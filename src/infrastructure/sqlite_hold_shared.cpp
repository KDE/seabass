// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/sqlite_hold_shared.hpp"

#include <sqlite3.h>

namespace seabass::infrastructure
{

SqliteHoldShared::SqliteHoldShared(const std::string &database)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(database.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    m_handle = handle;
    if (opened == SQLITE_OK) {
        // A connection that has the database to itself for a moment (a
        // checkpoint, a recovery) is waited for, not taken for a refusal.
        sqlite3_busy_timeout(handle, BusyTimeoutMs);
    }
    if (opened != SQLITE_OK || sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) != SQLITE_OK
        // The shared lock is taken by the first read, and kept in WAL mode.
        || sqlite3_exec(handle, "SELECT count(*) FROM sqlite_master;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        m_error = handle ? sqlite3_errmsg(handle) : "out of memory";
    }
}

SqliteHoldShared::~SqliteHoldShared()
{
    sqlite3_close(static_cast<sqlite3 *>(m_handle));
}

}  // namespace seabass::infrastructure
