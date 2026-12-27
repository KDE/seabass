// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/library_catalog_mtime.hpp"

#include <algorithm>
#include <system_error>
#include <vector>

#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace fs = std::filesystem;

std::vector<fs::path> libraryCatalogFiles(const fs::path &stickRoot)
{
    const fs::path engineMain = engine::engineMainDatabasePath(stickRoot);
    fs::path engineWal = engineMain;
    engineWal += "-wal";
    // exportLibrary.db (OneLibrary) is a catalog too, and the one a Seabass
    // cue edit on a rekordbox stick actually writes: the cues live in the
    // analysis files and the OneLibrary mirror, while export.pdb keeps the
    // date of the last rekordbox export. Without it, a stick edited after
    // its backup looked older than that backup, and the stick list offered
    // to put the backup back over the edits.
    return {
        stickRoot / "PIONEER" / "rekordbox" / "export.pdb",
        stickRoot / "PIONEER" / "rekordbox" / "exportLibrary.db",
        stickRoot / "PIONEER" / "rekordbox" / "exportLibrary.db-wal",
        engineMain,
        engineWal,
        engineMain.parent_path() / engine::HistoryDbName,
    };
}

std::int64_t libraryCatalogModifiedAt(const fs::path &stickRoot)
{
    std::int64_t newest = 0;
    for (const fs::path &candidate : libraryCatalogFiles(stickRoot)) {
        std::error_code ec;
        const fs::file_time_type time = seabass::infrastructure::lastWriteTime(candidate, ec);
        if (ec) {
            continue;
        }
        newest = std::max(newest, toUnixSeconds(time));
    }
    return newest;
}

}  // namespace seabass::infrastructure::stick_backup
