// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>

namespace seabass::infrastructure
{

// Whether every page of a database that differs from an earlier copy of it is
// one its log holds, so that Seabass's own log beside it accounts for all of
// it (#543). SQLite checkpoints a log into its database by itself.
//
// No says nothing about whose the others are: a connection of Seabass's that
// closes takes its log in and removes it, and the next one starts a new log
// that knows nothing of those pages. No as well where it can't be told, and
// where a rollback journal lies beside the database. Reads both files, page by
// page; an encrypted database is compared as it lies on the stick.
bool onlyItsLogChanged(const std::filesystem::path &database, const std::filesystem::path &copy);

}  // namespace seabass::infrastructure
