// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>

#include "application/path_key.hpp"
#include "infrastructure/scratch_database_vfs.hpp"
#include "infrastructure/stick_job_gate.hpp"

namespace seabass::infrastructure
{

// The project's path rule for the gate: a path spelled with other case,
// separators or Unicode composition than the job's root is still on that
// stick (application::normalizedPathKey, as stick_containment.cpp uses it).
inline bool stickJobPathMatches(const std::string &path, const std::string &root)
{
    return application::pathIsAtOrUnder(path, root);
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
