// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Apart from carry_on_check.cpp: <sqlite3.h> and the SQLCipher loader's
// own constants for the same names cannot meet in one file.

#include "gui/edit/carry_on_check.hpp"

#include <sqlite3.h>

namespace seabass::gui
{

// SQLite's quick_check of a plain database: its first complaint, or empty.
std::string plainSqliteQuickCheck(const std::string &path)
{
    sqlite3 *db = nullptr;
    std::string problem;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        problem = db ? sqlite3_errmsg(db) : "it does not open";
        sqlite3_close(db);
        return problem;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA quick_check(1)", -1, &stmt, nullptr) != SQLITE_OK) {
        problem = sqlite3_errmsg(db);
    } else {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            const std::string answer = text ? text : "";
            if (answer != "ok") {
                problem = answer;
            }
        } else {
            problem = sqlite3_errmsg(db);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    // One line: SQLite starts its answer with the database it checked.
    std::string line;
    for (const char c : problem) {
        if (c == '\n' || c == '\r') {
            if (!line.empty() && line.back() != ' ') {
                line += ' ';
            }
        } else {
            line += c;
        }
    }
    const std::string prefix = "*** in database main *** ";
    if (line.rfind(prefix, 0) == 0) {
        line.erase(0, prefix.size());
    }
    return line;
}

}  // namespace seabass::gui
