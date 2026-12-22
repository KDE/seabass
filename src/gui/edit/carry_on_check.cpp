// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/carry_on_check.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

bool endsWith(const std::string &text, const std::string &end)
{
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

// SQLite's own rule for a hot journal (pager.c, hasHotJournal()): one
// that is there, is not empty, and whose first byte is not zero. A
// database in journal_mode=PERSIST keeps its journal after every commit
// with the header zeroed, and TRUNCATE leaves it empty: neither is a
// write that did not finish.
bool hotJournal(const fs::path &journal)
{
    std::error_code ec;
    if (!fs::is_regular_file(journal, ec) || fs::file_size(journal, ec) == 0 || ec) {
        return false;
    }
    std::ifstream in(journal, std::ios::binary);
    char first = 0;
    return in.get(first) && first != 0;
}

// What an interrupted write leaves beside the catalogs in `dir`.
void leftovers(const fs::path &dir, std::vector<std::string> &found)
{
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return;
    }
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = pathToUtf8(it->path().filename());
        if (endsWith(name, ".tmp-seabass-write")) {
            found.push_back("an interrupted write left " + name + " behind");
        } else if (endsWith(name, "-journal") && hotJournal(it->path())) {
            found.push_back("an unfinished database write left " + name + " behind");
        }
    }
}

}  // namespace

bool problemBlocksAnyWrite(const std::string &problem)
{
    for (const char *blocking : {StickMountedReadOnly, StickAnotherLibrary, StickUnknownLibrary, StickCheckTimedOut,
                                 StickCheckUnreadable}) {
        if (problem == blocking) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> stickProblemsBeforeCarryingOn(const std::string &rekordboxPath, const std::string &enginePath)
{
    std::vector<std::string> found;
    const std::string any = rekordboxPath.empty() ? enginePath : rekordboxPath;
    if (any.empty()) {
        return found;
    }
    const std::string root = infrastructure::paths::normalStickRootForCatalogPath(any);
    if (infrastructure::media::isMountedReadOnly(root)) {
        found.push_back(StickMountedReadOnly);
        return found;
    }
    std::error_code ec;
    if (!rekordboxPath.empty()) {
        const fs::path pioneer = pathFromUtf8(rekordboxPath);
        leftovers(pioneer / "rekordbox", found);
        if (fs::exists(pioneer / "rekordbox" / "export.pdb", ec)) {
            try {
                infrastructure::rekordbox::KaitaiRekordboxReader(rekordboxPath).readTracks();
            } catch (const std::exception &e) {
                found.push_back(std::string("export.pdb does not read (") + e.what() + ")");
            }
        }
        if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordboxPath)) {
            try {
                const infrastructure::StickDatabaseRead read =
                    infrastructure::onelibrary::oneLibraryDatabaseRead(rekordboxPath);
                infrastructure::onelibrary::SqlCipherLibrary lib;
                infrastructure::onelibrary::SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
                db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(read.pathUtf8()));
                infrastructure::onelibrary::SqlCipherStatement check(db, "PRAGMA quick_check(1)");
                if (!check.step() || check.columnText(0) != "ok") {
                    found.push_back("exportLibrary.db failed SQLite's quick check");
                }
            } catch (const std::exception &e) {
                found.push_back(std::string("exportLibrary.db could not be checked (") + e.what() + ")");
            }
        }
    }
    if (!enginePath.empty()) {
        const fs::path database = pathFromUtf8(enginePath) / "Database2";
        leftovers(database, found);
        if (fs::exists(database / "m.db", ec)) {
            try {
                const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(enginePath);
                if (const std::string problem = plainSqliteQuickCheck(read.pathUtf8()); !problem.empty()) {
                    found.push_back("m.db failed SQLite's quick check (" + problem + ")");
                }
            } catch (const std::exception &e) {
                found.push_back(std::string("m.db could not be checked (") + e.what() + ")");
            }
        }
    }
    return found;
}

}  // namespace seabass::gui
