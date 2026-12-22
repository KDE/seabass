// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/restore_library_stamps.hpp"

#include <cctype>
#include <optional>
#include <system_error>

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stat_diff.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

namespace
{

bool sameWithoutCase(const std::string &a, const std::string &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// The main file's part of DbSetFingerprint::toHex(): change counter,
// schema cookie and size, the first 8 + 8 + 16 digits.
constexpr std::size_t MainPartDigits = 32;

bool sameMainFile(const std::string &live, const std::string &known)
{
    return live.size() > MainPartDigits && known.size() > MainPartDigits
        && live.compare(0, MainPartDigits, known, 0, MainPartDigits) == 0;
}

}  // namespace

bool isPlayerWrittenPath(const std::string &relative)
{
    const std::string first = relative.substr(0, relative.find('/'));
    return first.size() < relative.size() && (sameWithoutCase(first, "PIONEER") || sameWithoutCase(first, "Engine Library"));
}

std::vector<std::string> filesChangedSinceRestore(const fs::path &targetRoot, const std::vector<RestoreFileStamp> &stamps)
{
    using infrastructure::stick_backup::mtimeMatchesRecorded;
    std::vector<std::string> changed;
    for (const RestoreFileStamp &stamp : stamps) {
        const fs::path path = infrastructure::longPathSafe(targetRoot / seabass::pathFromUtf8(stamp.relative));
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            continue;
        }
        if (stamp.database) {
            const std::optional<infrastructure::stick_backup::DbSetFingerprint> live =
                infrastructure::stick_backup::fingerprintDbSet(path);
            const std::string hex = live ? live->toHex() : std::string();
            bool known = !hex.empty()
                && (hex == stamp.startFingerprint || hex == stamp.backupFingerprint || hex == stamp.finishedFingerprint);
            // Cut while the restore placed the set (review SHOULD): the
            // old -wal set aside, or the backup's main file placed and its
            // -wal not yet. A main file as before or as in the backup with
            // no log beside it is that; a player writing makes a log, or
            // changes the main file's counter.
            if (!known && live && !live->hasWal && !live->hasJournal) {
                known = sameMainFile(hex, stamp.startFingerprint) || sameMainFile(hex, stamp.backupFingerprint);
            }
            if (!known) {
                changed.push_back(stamp.relative);
            }
            continue;
        }
        const std::uint64_t size = fs::file_size(path, ec);
        if (ec) {
            changed.push_back(stamp.relative);
            continue;
        }
        const fs::file_time_type time = fs::last_write_time(path, ec);
        if (ec) {
            changed.push_back(stamp.relative);
            continue;
        }
        const std::int64_t mtime = infrastructure::stick_backup::toUnixSeconds(time);
        const bool asBefore = stamp.presentAtStart && size == stamp.startSize && mtimeMatchesRecorded(stamp.startMtimeUnix, mtime);
        const bool asBackup = size == stamp.backupSize && mtimeMatchesRecorded(stamp.backupMtimeUnix, mtime);
        if (!asBefore && !asBackup) {
            changed.push_back(stamp.relative);
        }
    }
    return changed;
}

}  // namespace seabass::application
