// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <system_error>
#include <thread>

#include "infrastructure/paths/presence.hpp"

namespace seabass::infrastructure
{

// Asks about a -wal or -journal, and asks again while the answer is
// "access denied". On Windows a file deleted while somebody still has it
// open stays in the directory until the last handle closes, and until
// then every stat and open of it is refused with access denied rather
// than "not there". A rollback journal is deleted by every commit, so a
// set being written answers that way for a moment, over and over, and
// the moment ends in one of the two answers the callers know: gone, or
// the next transaction's journal. Asked once, it read as a set that
// could not be read: 9 to 20 of 400 captures of a database being written
// (backup_database_capture_test case 4c on Windows, 2026-11-18).
// A sidecar that is refused for longer than this is refused for real,
// and the answer stays the error it was. 63 ms in all.
template <typename Ask>
auto askAgainWhileRefused(std::error_code &ec, Ask ask)
{
    auto answer = ask(ec);
    for (const int waitMs : {1, 2, 4, 8, 16, 32}) {
        // Refused, or (MinGW) seen by Windows after the library said gone:
        // a name in the middle of changing, so asked again (#217).
        if (ec != std::errc::permission_denied && ec != std::errc::resource_unavailable_try_again) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        answer = ask(ec);
    }
    return answer;
}

// The bytes in the log at `wal`: 0 when there is none; no answer when it
// cannot be looked at or is no file (Windows gives a folder in its place a
// size of 0, #415).
inline std::optional<std::uintmax_t> logBytes(const std::filesystem::path &wal)
{
    std::error_code ec;
    return askAgainWhileRefused(ec, [&wal](std::error_code &asked) -> std::optional<std::uintmax_t> {
        const Looked log = lookAt(wal);
        asked = log.error;
        if (log.notThere()) {
            return 0;
        }
        if (!log.isFile()) {
            return std::nullopt;
        }
        const std::uintmax_t size = std::filesystem::file_size(wal, asked);
        return asked ? std::nullopt : std::optional<std::uintmax_t>(size);
    });
}

}  // namespace seabass::infrastructure
