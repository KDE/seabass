// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/stick_catalogs.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>

#include "gui/library_catalog_cache.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_layout.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

StickCatalogRead readAllStickCatalogsAt(const std::string &libraryPath, LibraryCatalogCache::Detail detail,
                                        application::ProgressReporter &progress,
                                        const application::CancellationToken &cancel);

}  // namespace

StickCatalogRead readAllStickCatalogs(const std::string &libraryPath, application::ProgressReporter &progress,
                                        const application::CancellationToken &cancel)
{
    return readAllStickCatalogsAt(libraryPath, LibraryCatalogCache::Detail::Full, progress, cancel);
}

StickCatalogRead readAllStickCatalogTracks(const std::string &libraryPath, const application::CancellationToken &cancel)
{
    return readAllStickCatalogsAt(libraryPath, LibraryCatalogCache::Detail::Tracks,
                                  application::NullProgressReporter::instance(), cancel);
}

namespace
{

StickCatalogRead readAllStickCatalogsAt(const std::string &libraryPath, LibraryCatalogCache::Detail detail,
                                        application::ProgressReporter &progress,
                                        const application::CancellationToken &cancel)
{
    StickCatalogRead result;
    if (libraryPath.empty()) {
        return result;
    }

    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    const fs::path pioneerRoot = root / "PIONEER";

    auto read = [&](const char *format, const std::string &path,
                    std::optional<std::vector<domain::Track>> &into) {
        try {
            into = LibraryCatalogCache::instance().tracksFor(format, path, detail, progress, cancel);
        } catch (const application::OperationCancelled &) {
            throw;  // a cancelled scan is not a failed catalog
        } catch (const std::exception &) {
            result.failed.emplace_back(format);
        }
    };

    // A database that cannot be looked at may well be there: a failed read,
    // never "no such library".
    auto lookFor = [&](const char *format, const fs::path &database) {
        const infrastructure::Looked looked = infrastructure::lookAt(database);
        if (looked.cannotTell()) {
            result.failed.emplace_back(format);
            result.unlookable.push_back(pathToUtf8(database) + ": " + looked.error.message());
        }
        return looked;
    };

    if (lookFor("rekordbox", pioneerRoot / "rekordbox" / "export.pdb").presence == infrastructure::Presence::There) {
        read("rekordbox", pathToUtf8(pioneerRoot), result.catalogs.rekordbox);
    }
    if (lookFor("engine", infrastructure::engine::engineMainDatabasePath(root)).presence
        == infrastructure::Presence::There) {
        read("engine", pathToUtf8(infrastructure::engine::engineLibraryPath(root)), result.catalogs.engine);
    }
    const fs::path oneLibrary = pathFromUtf8(
        infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)));
    if (lookFor("onelibrary", oneLibrary).isFile()) {
        read("onelibrary", pathToUtf8(pioneerRoot), result.catalogs.oneLibrary);
    }
    return result;
}

}  // namespace

std::vector<std::string> stickLibrariesPresent(const std::string &libraryPath)
{
    std::vector<std::string> present;
    if (libraryPath.empty()) {
        return present;
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    const fs::path rekordbox = root / "PIONEER" / "rekordbox";
    for (const auto &[format, database] :
         {std::pair<const char *, fs::path>{"rekordbox", rekordbox / "export.pdb"},
          {"engine", infrastructure::engine::engineMainDatabasePath(root)},
          {"onelibrary", pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(
                             pathToUtf8(root / "PIONEER")))}}) {
        const infrastructure::Looked looked = infrastructure::lookAt(database);
        // As readAllStickCatalogsAt reads it: only a file is a OneLibrary.
        const bool there = std::string_view(format) == "onelibrary" ? looked.isFile() || looked.cannotTell()
                                                                    : !looked.notThere();
        if (there) {
            present.emplace_back(format);
        }
    }
    return present;
}

namespace
{

// Whether `folder` holds a file at any depth, or cannot be looked through.
bool holdsAFile(const fs::path &folder)
{
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code looked;
        if (it->symlink_status(looked).type() != fs::file_type::directory) {
            return true;
        }
    }
    return static_cast<bool>(ec);
}

}  // namespace

std::string libraryFolderWithoutDatabase(const std::string &libraryPath)
{
    if (libraryPath.empty()) {
        return {};
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    const auto notThere = [](const fs::path &path) { return infrastructure::lookAt(path).notThere(); };
    const fs::path engine = infrastructure::engine::engineLibraryPath(root);
    if (!notThere(engine) && notThere(infrastructure::engine::engineMainDatabasePath(root)) && holdsAFile(engine)) {
        return "Engine Library";
    }
    // One of rekordbox's two is enough: many sticks hold only one.
    const fs::path rekordbox = root / "PIONEER" / "rekordbox";
    if (!notThere(rekordbox) && notThere(rekordbox / "export.pdb") && notThere(rekordbox / "exportLibrary.db")
        && holdsAFile(rekordbox)) {
        return "PIONEER/rekordbox";
    }
    return {};
}

std::optional<size_t> plannedUnitsForAllStickCatalogs(const std::string &libraryPath,
                                                      const application::CancellationToken &cancel)
{
    if (libraryPath.empty()) {
        return 0;
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    const fs::path pioneerRoot = root / "PIONEER";
    auto &cache = LibraryCatalogCache::instance();
    std::optional<size_t> total = 0;
    auto add = [&](const char *format, const std::string &path) {
        const auto units = cache.plannedUnits(format, path, LibraryCatalogCache::Detail::Full, cancel);
        if (total && units) {
            *total += *units;
        } else {
            total = std::nullopt;
        }
    };
    std::error_code ec;
    if (fs::exists(pioneerRoot / "rekordbox" / "export.pdb", ec)) {
        add("rekordbox", pathToUtf8(pioneerRoot));
    }
    if (fs::exists(infrastructure::engine::engineMainDatabasePath(root), ec)) {
        add("engine", pathToUtf8(infrastructure::engine::engineLibraryPath(root)));
    }
    if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pathToUtf8(pioneerRoot))) {
        add("onelibrary", pathToUtf8(pioneerRoot));
    }
    return total;
}

std::string catalogPathForFormat(const std::string &libraryPath, const std::string &format)
{
    const fs::path stickRoot = pathFromUtf8(libraryPath).parent_path();
    // Generic, not native: see the header. Every caller makes a QString
    // of this.
    if (format == "engine") {
        return pathToGenericUtf8(infrastructure::engine::engineLibraryPath(stickRoot));
    }
    // rekordbox and onelibrary are two formats of one library, both
    // under PIONEER.
    return pathToGenericUtf8(stickRoot / "PIONEER");
}

std::int64_t catalogsLastModified(const std::string &libraryPath)
{
    if (libraryPath.empty()) {
        return 0;
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();

    // stick_backup's helper does the hard part, and the hard part is
    // Engine's write-ahead log.
    //
    // This function was originally a second, hand-rolled list of catalog
    // files that stat'ed m.db and stopped there. SQLite in WAL mode
    // writes commits to the -wal sidecar and only folds them back on a
    // checkpoint, so a track re-cued in Engine last night can leave
    // m.db's own mtime weeks old. The merge rule would then read that
    // stale date, decide the stick was older than the store, and both
    // refuse to back the new cues up and offer to overwrite them on a
    // restore -- the exact failure the rule exists to prevent, caused by
    // the date it rests on.
    std::int64_t newest = infrastructure::stick_backup::libraryCatalogModifiedAt(root);

    // Plus Device Library Plus, which that helper does not consult
    // because a stick backup does not need it and this does: it is a
    // third catalog a DJ's cues can live in, so a cue edit that lands
    // only there still has to date the stick.
    const fs::path oneLibrary = root / "PIONEER" / "rekordbox" / "exportLibrary.db";
    for (const fs::path &candidate : {oneLibrary, fs::path(oneLibrary) += "-wal"}) {
        std::error_code ec;
        const fs::file_time_type written = seabass::infrastructure::lastWriteTime(candidate, ec);
        if (ec) {
            continue;  // absent, or unreadable: not a date, so not an answer
        }
        newest = std::max(newest, infrastructure::stick_backup::toUnixSeconds(written));
    }
    return newest;
}

}  // namespace seabass::gui
