// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace seabass::application
{

// What a restore saw of one library file on the target (#232): the file as
// it was before the restore and as the backup has it. A restore cut off by
// a pulled stick leaves each of these files one or the other, since every
// file goes in place whole. Anything else found there when the person
// carries on was written by something else in between, a player most
// likely.
struct RestoreFileStamp
{
    std::string relative;  // under the target root, generic UTF-8
    bool presentAtStart = false;
    std::uint64_t startSize = 0;
    std::int64_t startMtimeUnix = 0;
    std::uint64_t backupSize = 0;
    std::int64_t backupMtimeUnix = 0;
    // A database's main file only: the DbSetFingerprint hex of the set at
    // the start, in the backup, and as the restore left it once it had
    // made the covers label-proof. Size and mtime cannot tell a database
    // from itself one commit later; these can.
    bool database = false;
    std::string startFingerprint;
    std::string backupFingerprint;
    std::string finishedFingerprint;
};

// True for a path under the libraries a player writes: PIONEER and Engine
// Library, the first folder compared without case. The music is not
// stamped; no player writes it.
bool isPlayerWrittenPath(const std::string &relative);

// The stamped files that are now neither as they were before the restore
// nor as the backup has them, by relative path. A file that is gone is not
// counted: a restore moves a database's logs aside, and the next run puts
// them back. A same-size rewrite within one mtime tick (FAT keeps two
// seconds) is not seen outside a database.
std::vector<std::string> filesChangedSinceRestore(const std::filesystem::path &targetRoot,
                                                  const std::vector<RestoreFileStamp> &stamps);

}  // namespace seabass::application
