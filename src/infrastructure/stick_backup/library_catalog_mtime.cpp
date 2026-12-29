// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/library_catalog_mtime.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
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

bool canBeTimeOfChange(std::int64_t unix, std::int64_t now)
{
    using namespace std::chrono;
    constexpr std::int64_t HourSeconds = 60 * 60;
    constexpr std::int64_t DaySeconds = 24 * HourSeconds;
    if (unix > now + DaySeconds) {
        return false;
    }
    // The last New Year's Day is a day like any other.
    if (unix > now - 366 * DaySeconds) {
        return true;
    }
    // Wherever the player thinks it is.
    for (const std::int64_t shift : {-14 * HourSeconds, std::int64_t(0), 14 * HourSeconds}) {
        const year_month_day date(floor<days>(sys_seconds(seconds(unix + shift))));
        if (date.month() == January && date.day() == day(1)) {
            return false;
        }
    }
    return true;
}

bool canBeClockShift(std::int64_t apart)
{
    constexpr std::int64_t QuarterHourSeconds = 15 * 60;
    constexpr std::int64_t LargestShiftSeconds = 14 * 60 * 60;
    constexpr std::int64_t FatStepSeconds = 2;
    const std::int64_t size = std::llabs(apart);
    const std::int64_t rest = size % QuarterHourSeconds;
    return size <= LargestShiftSeconds + FatStepSeconds
        && (rest <= FatStepSeconds || QuarterHourSeconds - rest <= FatStepSeconds);
}

namespace
{

std::int64_t changedAtOf(const std::vector<fs::path> &files,
                         const std::function<std::optional<std::int64_t>(const fs::path &)> &timeOf, std::int64_t now)
{
    std::int64_t newest = 0;
    for (const fs::path &file : files) {
        const std::optional<std::int64_t> time = timeOf(file);
        if (!time) {
            continue;
        }
        if (canBeTimeOfChange(*time, now)) {
            newest = std::max(newest, *time);
        } else if (file.extension() != ".db-wal" && file.filename() != engine::HistoryDbName) {
            return 0;
        }
    }
    return newest;
}

}  // namespace

std::int64_t libraryChangedAt(const std::function<std::optional<std::int64_t>(const fs::path &)> &timeOf, std::int64_t now)
{
    return changedAtOf(libraryCatalogFiles({}), timeOf, now);
}

std::int64_t libraryChangedAt(const fs::path &stickRoot, std::int64_t now)
{
    return changedAtOf(
        libraryCatalogFiles(stickRoot),
        [](const fs::path &file) {
            std::error_code ec;
            const fs::file_time_type time = seabass::infrastructure::lastWriteTime(file, ec);
            return ec ? std::nullopt : std::optional<std::int64_t>(toUnixSeconds(time));
        },
        now);
}

}  // namespace seabass::infrastructure::stick_backup
