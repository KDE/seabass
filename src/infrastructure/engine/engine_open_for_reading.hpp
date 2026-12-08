// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <djinterop/djinterop.hpp>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/djinterop_open.hpp"

namespace seabass::infrastructure::engine
{

// The Engine library for a read, opened read-only. load_database() opens
// read-write, and such a read may stay open while Undo or a large save
// renames a new m.db over the one it has. It then found the next write's
// journal by name, saw no lock on its own file, took the journal for a
// crashed write's and deleted it (#266). A read-only connection cannot: it
// fails with "attempt to write a readonly database".
//
// A journal a pulled stick left is no obstacle: StickDatabaseRead gives a
// read a copy then, with the journal rolled back in it. A save's own
// lookups (ReadFor::Writing) read the live file and open it as before.
inline djinterop::database openEngineForReading(const StickDatabaseRead &read, ReadFor purpose = ReadFor::Reading)
{
    const DjinteropOpensReadOnly readOnly(purpose == ReadFor::Reading);
    return djinterop::engine::load_database(read.rootUtf8());
}

// database_exists() opens the library too.
inline bool engineExistsForReading(const StickDatabaseRead &read)
{
    const DjinteropOpensReadOnly readOnly(true);
    return djinterop::engine::database_exists(read.rootUtf8());
}

}  // namespace seabass::infrastructure::engine
