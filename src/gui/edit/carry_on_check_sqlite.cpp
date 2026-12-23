// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Apart from carry_on_check.cpp: <sqlite3.h> and the SQLCipher loader's
// own constants for the same names cannot meet in one file.

#include "gui/edit/carry_on_check.hpp"

#include <cstdlib>
#include <stdexcept>

#include <sqlite3.h>

namespace seabass::gui
{

namespace
{

// What SQLite answers for a file whose content is wrong. Any other error is
// about reaching the file.
bool saysDamaged(int code)
{
    const int primary = code & 0xff;
    return primary == SQLITE_CORRUPT || primary == SQLITE_NOTADB;
}

}  // namespace

bool stoppedByAReadError(const std::string &answer)
{
    // "Tree 5 page 6: unable to get the page. error code=522",
    // "Tree 5 page 6: btreeInitPage() returns error code 11"
    const std::string said = "error code";
    const auto at = answer.find(said);
    if (at == std::string::npos || at + said.size() + 1 >= answer.size()) {
        return false;
    }
    const int code = std::atoi(answer.c_str() + at + said.size() + 1);
    return code > 0 && !saysDamaged(code);
}

// SQLite's check of a plain database: its first complaint, or empty.
std::string plainSqliteCheck(const std::string &path, const char *pragma)
{
    sqlite3 *db = nullptr;
    std::string problem;
    bool checked = true;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        problem = db ? sqlite3_errmsg(db) : "it does not open";
        sqlite3_close(db);
        throw std::runtime_error(problem);
    }
    // As long as SqlCipherDb waits.
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, pragma, -1, &stmt, nullptr) != SQLITE_OK) {
        problem = sqlite3_errmsg(db);
        checked = saysDamaged(sqlite3_errcode(db));
    } else {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            const std::string answer = text ? text : "";
            if (answer != "ok") {
                problem = answer;
                checked = !stoppedByAReadError(answer);
            }
        } else {
            problem = sqlite3_errmsg(db);
            checked = saysDamaged(rc);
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
    if (!checked) {
        throw std::runtime_error(line);
    }
    return line;
}

}  // namespace seabass::gui
