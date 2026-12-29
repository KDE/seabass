// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>

namespace seabass::infrastructure
{

// Who wrote the pages of a database that differ from an earlier copy of it,
// as the -wal of Seabass's own beside it tells (#543). SQLite checkpoints a
// log into its database by itself, so a database that changed under a log of
// Seabass's may hold nothing but Seabass's own pages.
enum class PagesFrom {
    OurLog,       // each is a page the log holds, or none differs
    Elsewhere,    // none is
    BothOrUnsure  // some are, or it can't be told: treat the log as in use
};

// `copy`: the database from before the log's first frame. Unsure as well
// where the log was started over since, as what it held before is gone, and
// where a rollback journal lies beside the database. Reads both files, page
// by page; an encrypted database is compared as it lies on the stick.
PagesFrom whereChangedPagesAreFrom(const std::filesystem::path &database, const std::filesystem::path &copy);

}  // namespace seabass::infrastructure
