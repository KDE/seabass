// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>

#include "application/path_key.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/scratch_database_vfs.hpp"
#include "infrastructure/stick_job_gate.hpp"

namespace seabass::infrastructure
{

// The project's path rule for the gate: a path spelled with other case,
// separators or Unicode composition than the job's root is still on that
// stick (application::normalizedPathKey, as stick_containment.cpp uses it).
// Whether the computer's own file system, where sticks are mounted, tells
// "DJ" from "dj". Linux does; Windows and macOS (APFS, HFS+ by default) do
// not.
inline constexpr bool mountPointsKeepCase()
{
#if defined(_WIN32) || defined(__APPLE__)
    return false;
#else
    return true;
#endif
}

// A path on the stick at `root`. The root, a mount point, is compared as
// the computer's file system compares it (#342: /media/u/DJ and
// /media/u/dj are two sticks on Linux); below it, as the stick's own
// (FAT, exFAT) does, case folded (pathIsAtOrUnder).
inline bool stickJobPathMatches(const std::string &path, const std::string &root)
{
    if (!application::pathIsAtOrUnder(path, root)) {
        return false;
    }
    if (!mountPointsKeepCase()) {
        return true;
    }
    const auto spelled = [](const std::string &p) {
        std::string s = application::composedPathSpelling(
            pathToGenericUtf8(pathFromUtf8(p).lexically_normal()));
        while (s.size() > 1 && s.back() == '/') {
            s.pop_back();
        }
        return s;
    };
    const std::string at = spelled(path);
    const std::string under = spelled(root);
    return at.compare(0, under.size(), under) == 0 && (at.size() == under.size() || at[under.size()] == '/');
}

// How a job holds its stick in StickJobGate (#402). Also installs the
// SQLite VFS that refuses an open for writing of a database on a held
// stick (scratch_database_vfs.cpp), so every writer that opens SQLite
// itself is refused too, not only libdjinterop's and SQLCipher's.
[[nodiscard]] inline StickJobGate::Scope holdStickForJob(const std::filesystem::path &root, const std::string &purpose)
{
    installScratchDatabaseVfs();
    return StickJobGate::instance().hold(root, purpose, &stickJobPathMatches);
}

}  // namespace seabass::infrastructure
