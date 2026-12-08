// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <sqlite3.h>

// Read ahead of every libdjinterop source file (see CMakeLists.txt, after
// add_subdirectory(third_party/libdjinterop)), and by nothing else.
//
// libdjinterop opens m.db without a busy timeout and hands its connection
// to nobody, so a write that met any read of m.db failed at once with
// "database is locked" and the save was rolled back. Here each connection
// it opens waits as long as Seabass's own do.
static inline int seabassOpenWithBusyTimeout(const char *file, sqlite3 **db, int flags, const char *vfs)
{
    const int result = sqlite3_open_v2(file, db, flags, vfs);
    if (result == SQLITE_OK) {
        sqlite3_busy_timeout(*db, 5000);
    }
    return result;
}
#define sqlite3_open_v2(file, db, flags, vfs) seabassOpenWithBusyTimeout(file, db, flags, vfs)
