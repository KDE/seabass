// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

#include <sqlite3.h>

#include "djinterop_open.hpp"
#include "../stick_job_gate.hpp"

// Read ahead of every libdjinterop source file (see CMakeLists.txt, after
// add_subdirectory(third_party/libdjinterop)), and by nothing else.
//
// libdjinterop opens m.db without a busy timeout and hands its connection
// to nobody, so a write that met any read of m.db failed at once with
// "database is locked" and the save was rolled back. Here each connection
// it opens waits as long as Seabass's own do.
//
// And it opens read-write whatever it is for. A read of ours asks for
// read-only (DjinteropOpensReadOnly). Not Engine 1.x, which libdjinterop
// attaches to a ":memory:" database: a journal left there has only that
// read-write open to roll it back.
//
// An open for writing of a database on a stick a backup or a restore has
// (StickJobGate, #402) is refused, saying why: the open alone may roll a
// journal back, and what follows writes.
static inline int seabassOpenForDjinterop(const char *file, sqlite3 **db, int flags, const char *vfs)
{
    const bool inMemory = std::string_view(file) == ":memory:";
    if (DjinteropOpensReadOnly::active() && !inMemory) {
        flags = (flags & ~(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) | SQLITE_OPEN_READONLY;
    }
    if (!inMemory && (flags & SQLITE_OPEN_READWRITE) != 0) {
        const auto job = seabass::infrastructure::StickJobGate::instance().jobAt(
            std::filesystem::path(reinterpret_cast<const char8_t *>(file)));
        if (job) {
            throw std::runtime_error(seabass::infrastructure::StickJobGate::refusalSentence(job->purpose));
        }
    }
    const int result = sqlite3_open_v2(file, db, flags, vfs);
    if (result == SQLITE_OK) {
        sqlite3_busy_timeout(*db, 5000);
    }
    return result;
}
#define sqlite3_open_v2(file, db, flags, vfs) seabassOpenForDjinterop(file, db, flags, vfs)
