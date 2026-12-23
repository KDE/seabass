// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/carry_on_check.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <new>
#include <stdexcept>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

bool endsWith(const std::string &text, const std::string &end)
{
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

// Not being able to look is a finding of its own, never "nothing there".
std::string notLookedAt(const std::string &what, const std::error_code &why)
{
    return what + " could not be looked at (" + why.message() + ")";
}

// Whether `file` is there to be checked; says so when that cannot be told.
bool thereToCheck(const fs::path &file, std::vector<std::string> &found)
{
    const infrastructure::Looked looked = infrastructure::lookAt(file);
    if (looked.cannotTell()) {
        found.push_back(notLookedAt(pathToUtf8(file.filename()), looked.error));
    }
    return looked.presence == infrastructure::Presence::There;
}

// SQLite's own rule for a hot journal (pager.c, hasHotJournal()): one
// that is there, is not empty, and whose first byte is not zero. A
// database in journal_mode=PERSIST keeps its journal after every commit
// with the header zeroed, and TRUNCATE leaves it empty: neither is a
// write that did not finish.
void unfinishedWrite(const fs::path &journal, std::vector<std::string> &found)
{
    if (!thereToCheck(journal, found)) {
        return;
    }
    std::error_code ec;
    if (fs::is_directory(journal, ec)) {
        return;
    }
    const std::string name = pathToUtf8(journal.filename());
    const auto size = fs::file_size(journal, ec);
    if (ec) {
        found.push_back(notLookedAt(name, ec));
        return;
    }
    if (size == 0) {
        return;
    }
    std::ifstream in(journal, std::ios::binary);
    char first = 0;
    if (!in.get(first)) {
        found.push_back(name + " could not be read");
    } else if (first != 0) {
        found.push_back("an unfinished database write left " + name + " behind");
    }
}

// What an interrupted write leaves beside the catalogs in `dir`.
void leftovers(const fs::path &dir, std::vector<std::string> &found)
{
    const std::string folder = "the folder " + pathToUtf8(dir.filename());
    const infrastructure::Looked looked = infrastructure::lookAt(dir);
    if (looked.cannotTell()) {
        found.push_back(notLookedAt(folder, looked.error));
    }
    if (!looked.isFolder()) {
        return;
    }
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = pathToUtf8(it->path().filename());
        if (endsWith(name, ".tmp-seabass-write")) {
            found.push_back("an interrupted write left " + name + " behind");
        } else if (endsWith(name, "-journal")) {
            unfinishedWrite(it->path(), found);
        }
    }
    if (ec) {
        found.push_back(folder + " could not be listed (" + ec.message() + ")");
    }
}

// Read from a copy. Throws when it cannot be read or checked.
bool oneLibraryPasses(const std::string &rekordboxPath, const char *pragma)
{
    const infrastructure::StickDatabaseRead read = infrastructure::onelibrary::oneLibraryDatabaseRead(rekordboxPath);
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(read.pathUtf8()));
    infrastructure::onelibrary::SqlCipherStatement check(db, pragma);
    const std::string answer = check.step() ? check.columnText(0) : std::string();
    if (stoppedByAReadError(answer)) {
        throw std::runtime_error("a part of it could not be read");
    }
    return answer == "ok";
}

// Whether export.pdb parses, read as Carry On's check does. False only when
// it was read whole and its content failed twice. A page size of nothing, or
// of more than the file, is no export: a file of zeros has no tables, and
// would parse.
bool exportPdbPasses(const std::string &rekordboxPath, std::string &notChecked)
{
    const fs::path pdb = pathFromUtf8(rekordboxPath) / "rekordbox" / "export.pdb";
    const auto readWhole = [&] {
        std::string why;
        auto bytes = infrastructure::readWholeFile(pdb, &why);
        if (!bytes) {
            notChecked = "export.pdb could not be checked (" + why + ")";
        }
        return bytes;
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto bytes = readWhole();
        if (!bytes) {
            return true;
        }
        std::uint32_t pageSize = 0;
        for (std::size_t i = 0; i < 4 && bytes->size() >= 8; ++i) {
            pageSize |= std::uint32_t{static_cast<unsigned char>((*bytes)[4 + i])} << (8 * i);
        }
        if (pageSize == 0 || pageSize > bytes->size()) {
            continue;
        }
        try {
            infrastructure::rekordbox::KaitaiRekordboxReader(rekordboxPath).readTracks();
            return true;
        } catch (const std::bad_alloc &) {
            notChecked = "export.pdb could not be checked (there is not enough memory)";
            return true;
        } catch (const std::exception &) {
        }
    }
    // Gone or unreadable since: that is what failed, not the content.
    return !readWhole();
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
    if (!rekordboxPath.empty()) {
        const fs::path pioneer = pathFromUtf8(rekordboxPath);
        leftovers(pioneer / "rekordbox", found);
        if (thereToCheck(pioneer / "rekordbox" / "export.pdb", found)) {
            try {
                infrastructure::rekordbox::KaitaiRekordboxReader(rekordboxPath).readTracks();
            } catch (const std::exception &e) {
                found.push_back(std::string("export.pdb does not read (") + e.what() + ")");
            }
        }
        if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordboxPath)) {
            try {
                if (!oneLibraryPasses(rekordboxPath, "PRAGMA quick_check(1)")) {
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
        if (thereToCheck(database / "m.db", found)) {
            try {
                const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(enginePath);
                if (const std::string problem = plainSqliteCheck(read.pathUtf8()); !problem.empty()) {
                    found.push_back("m.db failed SQLite's quick check (" + problem + ")");
                }
            } catch (const std::exception &e) {
                found.push_back(std::string("m.db could not be checked (") + e.what() + ")");
            }
        }
    }
    return found;
}

bool restOfStickReads(const std::string &archive, const std::string &rekordboxPath, const std::string &enginePath,
                      const std::set<std::string> &damaged)
{
    const auto reads = [](const fs::path &file) {
        return infrastructure::undoWholeHashOfFile(file).has_value();
    };
    // An empty file reads anywhere, and proves nothing.
    const auto isEmpty = [](const fs::path &file) {
        std::error_code ec;
        return fs::file_size(infrastructure::longPathSafe(file), ec) == 0 && !ec;
    };
    if (!reads(pathFromUtf8(archive)) || isEmpty(pathFromUtf8(archive))) {
        return false;
    }
    std::vector<fs::path> libraries;
    if (!rekordboxPath.empty()) {
        libraries.push_back(pathFromUtf8(rekordboxPath) / "rekordbox" / "export.pdb");
        libraries.push_back(pathFromUtf8(rekordboxPath) / "rekordbox" / "exportLibrary.db");
    }
    if (!enginePath.empty()) {
        libraries.push_back(pathFromUtf8(enginePath) / "Database2" / "m.db");
    }
    int damagedLibraries = 0;
    bool anotherFails = false;
    for (const fs::path &library : libraries) {
        if (damaged.contains(application::normalizedPathKey(pathToUtf8(library)))) {
            ++damagedLibraries;
        } else if (infrastructure::lookAt(library).presence == infrastructure::Presence::NotThere || isEmpty(library)) {
            continue;
        } else if (reads(library)) {
            return true;
        } else {
            anotherFails = true;  // one that cannot be looked at, too
        }
    }
    // No library reads. With one on the stick, the backup has to do.
    return !anotherFails && damagedLibraries < 2;
}

AfterUnfinishedSave damagedByUnfinishedSave(const std::string &rekordboxPath, const std::string &enginePath,
                                            const std::string &archive, const std::set<std::string> &backedUp)
{
    AfterUnfinishedSave result;
    const auto isDamaged = [&](const std::string &name, const std::string &library, bool inBackup) {
        if (result.damaged.empty()) {
            result.damaged = name + " is damaged";
        }
        (inBackup ? result.mended : result.staysSo).insert(library);
    };
    struct NotRead
    {
        std::string name;
        std::string library;
        std::string key;  // of the file that does not read, the database or its log
        bool inBackup = false;
    };
    std::vector<NotRead> notRead;
    // Both are looked at: one that is damaged counts for more than one that
    // could not be checked, since only that one needs the undo.
    const auto look = [&](const std::string &name, const std::string &library, const fs::path &database, const auto &passes) {
        bool damaged = false;
        std::string notChecked;
        try {
            damaged = !passes(notChecked);
        } catch (const infrastructure::onelibrary::SqlCipherError &e) {
            const int code = e.code() & 0xff;
            if (code == infrastructure::onelibrary::SQLITE_CORRUPT || code == infrastructure::onelibrary::SQLITE_NOTADB) {
                damaged = true;
            } else {
                notChecked = name + " could not be checked (" + e.what() + ")";
            }
        } catch (const std::exception &e) {
            notChecked = name + " could not be checked (" + e.what() + ")";
        }
        const std::string file = pathToUtf8(database);
        const bool inBackup = backedUp.contains(application::normalizedPathKey(file));
        if (damaged) {
            isDamaged(name, library, inBackup);
            return;
        }
        const auto doesNotRead = [&file]() -> std::string {
            for (const char *part : {"", "-wal", "-journal"}) {
                if (!infrastructure::damageReading(file + part).empty()) {
                    return file + part;
                }
            }
            return {};
        };
        if (!notChecked.empty() && !archive.empty() && !doesNotRead().empty()) {
            if (const std::string part = doesNotRead(); !part.empty()) {
                const std::string key = application::normalizedPathKey(part);
                notRead.push_back({name, library, key, inBackup || backedUp.contains(key)});
                return;
            }
        }
        if (result.notChecked.empty()) {
            result.notChecked = notChecked;
        }
    };
    look("exportLibrary.db", "the rekordbox library",
         pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(rekordboxPath)), [&](std::string &) {
        return rekordboxPath.empty() || !infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordboxPath)
               || oneLibraryPasses(rekordboxPath, "PRAGMA integrity_check(1)");
    });
    look("m.db", "the Engine library", pathFromUtf8(enginePath) / "Database2" / "m.db", [&](std::string &notChecked) {
        std::vector<std::string> found;
        const bool toCheck = !enginePath.empty() && thereToCheck(pathFromUtf8(enginePath) / "Database2" / "m.db", found);
        if (!found.empty()) {
            notChecked = found.front();
        }
        if (!toCheck) {
            return true;
        }
        const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(enginePath);
        return plainSqliteCheck(read.pathUtf8(), "PRAGMA integrity_check(1)").empty();
    });
    look("export.pdb", "the rekordbox library", pathFromUtf8(rekordboxPath) / "rekordbox" / "export.pdb",
         [&](std::string &notChecked) {
        std::vector<std::string> found;
        const bool toCheck = !rekordboxPath.empty()
                             && thereToCheck(pathFromUtf8(rekordboxPath) / "rekordbox" / "export.pdb", found);
        if (!found.empty()) {
            notChecked = found.front();
        }
        return !toCheck || exportPdbPasses(rekordboxPath, notChecked);
    });
    // Asked once, of all that does not read, as Undo asks it.
    std::set<std::string> keys;
    std::set<std::string> libraries;
    for (const NotRead &part : notRead) {
        keys.insert(part.key);
        libraries.insert(part.library);
    }
    if (!notRead.empty() && !restOfStickReads(archive, rekordboxPath, enginePath, keys)) {
        result.stickFails = libraries.size() == 1 ? *libraries.begin() : "the rekordbox and Engine libraries";
    } else {
        for (const NotRead &part : notRead) {
            isDamaged(part.name, part.library, part.inBackup);
        }
    }
    // One library in two files: one of them stays damaged.
    for (const std::string &library : result.staysSo) {
        result.mended.erase(library);
    }
    return result;
}

}  // namespace seabass::gui
