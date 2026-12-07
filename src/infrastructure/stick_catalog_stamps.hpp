// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

// The catalog databases of a stick as they are now, to tell whether
// anything wrote them between two moments: a task that waited for its
// pulled stick takes them before the wait and compares after the same
// stick came back (#229). StickDatabaseStamp for each, the one the read
// copies are checked with: size, time and header of the database, its
// -wal and its -journal (the change counter, the WAL's salts and size).
//
// rekordbox's export.pdb and exportExt.pdb, OneLibrary's exportLibrary.db
// and every database in Engine's Database2. Not the analysis files: a
// rekordbox export that rewrites them rewrites export.pdb too, and
// stamping every ANLZ file on a stick is thousands of reads.
//
// Keyed by path, a file that is not there stamped as absent: one that
// appears or goes counts as a change.
using StickCatalogStamps = std::map<std::string, StickDatabaseStamp>;

inline std::vector<std::filesystem::path> stickCatalogFiles(const std::string &rekordboxPath,
                                                            const std::string &enginePath)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    if (!rekordboxPath.empty()) {
        const fs::path dir = pathFromUtf8(rekordboxPath) / "rekordbox";
        for (const char *name : {"export.pdb", "exportExt.pdb", "exportLibrary.db"}) {
            files.push_back(dir / name);
        }
    }
    if (!enginePath.empty()) {
        const fs::path dir = pathFromUtf8(enginePath) / "Database2";
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code typeEc;
            if (it->path().extension() == ".db" && it->is_regular_file(typeEc)) {
                files.push_back(it->path());
            }
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

inline StickCatalogStamps stampStickCatalogs(const std::string &rekordboxPath, const std::string &enginePath)
{
    StickCatalogStamps stamps;
    for (const auto &file : stickCatalogFiles(rekordboxPath, enginePath)) {
        stamps.emplace(pathToUtf8(file), StickDatabaseStamp::of(file));
    }
    return stamps;
}

// The file names of the catalogs that differ from `before`, in order.
inline std::vector<std::string> stickCatalogsChangedSince(const StickCatalogStamps &before,
                                                          const std::string &rekordboxPath,
                                                          const std::string &enginePath)
{
    StickCatalogStamps now = stampStickCatalogs(rekordboxPath, enginePath);
    // A database there before and gone now is stamped absent.
    for (const auto &[path, stamp] : before) {
        if (!now.count(path)) {
            now.emplace(path, StickDatabaseStamp::of(pathFromUtf8(path)));
        }
    }
    std::vector<std::string> changed;
    for (const auto &[path, stamp] : now) {
        const auto then = before.find(path);
        const StickDatabaseStamp absent;
        if (!(stamp == (then == before.end() ? absent : then->second))) {
            changed.push_back(pathToUtf8(pathFromUtf8(path).filename()));
        }
    }
    return changed;
}

}  // namespace seabass::infrastructure
