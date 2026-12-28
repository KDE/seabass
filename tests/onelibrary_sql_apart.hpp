// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// One statement on an exportLibrary.db, for tests that include sqlite3.h:
// sqlcipher_dyn.hpp names SQLite's constants itself, so the two cannot
// share a translation unit. Defined in onelibrary_sql_apart.cpp.

#include <cstdint>
#include <string>
#include <vector>

namespace seabass::gui
{
class SaveContext;
}

namespace seabass::testing
{

// Runs `sql` on the OneLibrary database `db` through SQLCipher with its
// key; the first column of the first row it gives (empty when none), or
// "error: " and what went wrong.
std::string oneLibrarySqlApart(const std::string &db, const std::string &sql, bool readOnly);

// Runs `sql` on `db` as rekordbox does while it keeps the library open: its
// write goes into the -wal beside the database, which stays as it closes
// (#514). Empty, or "error: " and what went wrong.
std::string oneLibraryWriteLeavingLogApart(const std::string &db, const std::string &sql);

// OneLibraryCueWriter::dbPathFor().
std::string oneLibraryDbApart(const std::string &pioneerRoot);

// The ids of the playlists (not folders) of the library, in its order.
std::vector<std::int64_t> oneLibraryPlaylistsApart(const std::string &pioneerRoot);

// Renames a playlist through the save's own OneLibrary writer
// (sharedOneLibraryWriter()), as a change of the save does.
bool renameOneLibraryPlaylistInSaveApart(gui::SaveContext &ctx, const std::string &pioneerRoot, std::int64_t id,
                                         const std::string &name);

}  // namespace seabass::testing
