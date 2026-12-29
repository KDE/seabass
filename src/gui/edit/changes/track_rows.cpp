// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/track_rows.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>

#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/product_names.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// Engine's track paths, a row without one too (empty). Reading: without
// touching the stick, from the copy every reader shares where opening m.db
// would write beside it (a WAL one, at 3 s per 100 MB). Writing: a save's
// own write root, live.
std::vector<std::pair<std::int64_t, std::string>> enginePathsIn(const std::string &engineRoot,
                                                                infrastructure::ReadFor purpose)
{
    const auto read =
        infrastructure::StickDatabaseRead::engine(engineRoot, infrastructure::StickDatabaseRead::IfNoCopy::Make, purpose);
    return infrastructure::engine::engineTrackPathsOfEveryRow(read.rootUtf8());
}

std::vector<std::pair<std::int64_t, std::string>> pdbPaths(const infrastructure::rekordbox::PdbRowWriter &pdb)
{
    std::vector<std::pair<std::int64_t, std::string>> paths;
    for (const auto &row : pdb.trackPathRows()) {
        paths.emplace_back(row.id, row.filePath);
    }
    return paths;
}

QString catalogName(const char *catalog)
{
    if (std::string_view(catalog) == "engine" || std::string_view(catalog) == "Engine")
        return productName(domain::product_names::kEngineDj);
    return QString::fromLatin1(catalog);
}

struct OneLibraryPathsRead
{
    std::vector<std::pair<std::int64_t, std::string>> rows;
};
constexpr const char *OneLibraryPathsKey = "track-edit:onelibrary-paths";
struct EnginePathsRead
{
    std::vector<std::pair<std::int64_t, std::string>> rows;
};
constexpr const char *EnginePathsKey = "track-edit:engine-paths:";

}  // namespace

std::string exportPdbOf(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

std::string engineDbOf(const std::string &enginePath)
{
    return pathToUtf8(pathFromUtf8(enginePath) / "Database2" / "m.db");
}

bool isFile(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
    const infrastructure::Looked looked = infrastructure::lookAt(pathFromUtf8(path));
    if (looked.cannotTell()) {
        throw std::runtime_error("Seabass could not look at " + path + ". Check the stick is still there, then try "
                                 "again.");
    }
    return looked.isFile();
}

bool mayBeThere(const std::string &path)
{
    return !infrastructure::lookAt(pathFromUtf8(path)).notThere();
}

bool hasPdb(const std::string &pioneer)
{
    return !pioneer.empty() && isFile(exportPdbOf(pioneer));
}

bool hasOneLibrary(const std::string &pioneer)
{
    return !pioneer.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer);
}

bool hasEngine(const std::string &engine)
{
    return !engine.empty() && isFile(engineDbOf(engine));
}

std::function<std::string(const std::string &)> rekordboxJoin(const std::string &pioneer)
{
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(pioneer);
    return [stickRoot](const std::string &stored) {
        return infrastructure::rekordbox::trackFilePathOnStick(stickRoot, stored);
    };
}

std::function<std::string(const std::string &)> engineJoin(const std::string &engine)
{
    return [engine](const std::string &stored) {
        return pathToUtf8((pathFromUtf8(engine) / pathFromUtf8(stored)).lexically_normal());
    };
}

CatalogRows pdbRows(const infrastructure::rekordbox::PdbRowWriter &pdb, const std::string &pioneer,
                    const std::string &filePath, infrastructure::paths::FolderNames &folders)
{
    return matchRows(pdbPaths(pdb), filePath, rekordboxJoin(pioneer), folders);
}

// An Engine 1.x library on the stick: m.db at the library folder's top
// level and no Database2. The stick scan hands no Engine path over for
// one (it looks for Database2/m.db only), so it is looked for from the
// stick's root as well as at `engine`.
bool hasEngine1x(const std::string &pioneer, const std::string &engine)
{
    std::vector<fs::path> libraries;
    if (!engine.empty()) {
        libraries.push_back(pathFromUtf8(engine));
    }
    if (!pioneer.empty()) {
        libraries.push_back(pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneer)) / "Engine Library");
    }
    for (const auto &library : libraries) {
        if (!isFile(pathToUtf8(library / "Database2" / "m.db")) && isFile(pathToUtf8(library / "m.db"))) {
            return true;
        }
    }
    return false;
}

namespace
{
const std::vector<std::pair<std::int64_t, std::string>> &oneLibraryPathsOf(SaveContext &ctx, const std::string &pioneer)
{
    return ctx.sharedForWholeSave<OneLibraryPathsRead>(OneLibraryPathsKey, [&] {
        auto read = std::make_unique<OneLibraryPathsRead>();
        read->rows = infrastructure::onelibrary::oneLibraryContentPaths(pioneer);
        return read;
    }).rows;
}

// Engine untouched by this save so far is read once for the whole save, as
// OneLibrary is above: a WAL-mode m.db is copied for each read (#108). Once a
// change of this save writes Engine, its session's copy is what is read, afresh.
std::vector<std::pair<std::int64_t, std::string>> enginePathsNow(SaveContext &ctx, const std::string &engine)
{
    if (const FormatWriteSession *existing = existingFormatWriteSession(ctx, "engine", engine)) {
        return enginePathsIn(existing->writeRoot(), infrastructure::ReadFor::Writing);
    }
    return ctx.sharedForWholeSave<EnginePathsRead>(std::string(EnginePathsKey) + engine, [&] {
        auto read = std::make_unique<EnginePathsRead>();
        read->rows = enginePathsIn(engine, infrastructure::ReadFor::Reading);
        return read;
    }).rows;
}
}  // namespace

CatalogRows oneLibraryRowsNow(SaveContext &ctx, const std::string &pioneer, const std::string &filePath, bool writing)
{
    if (writing) {
        return matchRows(sharedOneLibraryWriter(ctx, pioneer).contentPaths(), filePath, rekordboxJoin(pioneer), askWhoseRow(ctx).folders);
    }
    // Once a change of this save writes OneLibrary, what its writer has by
    // now: an earlier change may have given the file a row (#425).
    if (auto *writer = existingOneLibraryWriter(ctx, pioneer)) {
        return matchRows(writer->contentPaths(), filePath, rekordboxJoin(pioneer), askWhoseRow(ctx).folders);
    }
    // Else read once for the whole save, however many tracks it edits: each
    // read is a copy of the database (see oneLibraryContentPaths).
    return matchRows(oneLibraryPathsOf(ctx, pioneer), filePath, rekordboxJoin(pioneer), askWhoseRow(ctx).folders);
}

CatalogRows engineRowsNow(SaveContext &ctx, const std::string &engine, const std::string &filePath,
                          const FormatWriteSession *writing)
{
    if (writing) {
        return matchRows(infrastructure::engine::engineTrackPaths(writing->writeRoot()), filePath,
                         engineJoin(engine), askWhoseRow(ctx).folders);
    }
    return matchRows(enginePathsNow(ctx, engine), filePath, engineJoin(engine), askWhoseRow(ctx).folders);
}

std::vector<std::pair<std::int64_t, std::string>> filesNamedNow(SaveContext &ctx, const std::string &format,
                                                                const std::string &catalog, NumbersOf numbersOf)
{
    const auto joined = [&](const std::vector<std::pair<std::int64_t, std::string>> &rows,
                           const std::function<std::string(const std::string &)> &onStick) {
        std::vector<std::pair<std::int64_t, std::string>> files;
        for (const auto &[id, path] : rows) {
            if (numbersOf == NumbersOf::RowsWithAFile) {
                if (!path.empty()) {
                    files.emplace_back(id, onStick(path));
                }
                continue;
            }
            try {
                files.emplace_back(id, path.empty() ? std::string() : onStick(path));
            } catch (const std::exception &e) {
                // Not UTF-8, say. That row alone is not known.
                ctx.log().record("row " + std::to_string(id) + " of " + format + ": its path could not be read: " + e.what());
            }
        }
        return files;
    };
    if (format == "onelibrary") {
        auto *writer = existingOneLibraryWriter(ctx, catalog);
        return joined(writer ? writer->contentPaths() : oneLibraryPathsOf(ctx, catalog), rekordboxJoin(catalog));
    }
    if (format == "engine") {
        return joined(enginePathsNow(ctx, catalog), engineJoin(catalog));
    }
    const FormatWriteSession *existing = existingFormatWriteSession(ctx, format, catalog);
    const std::string root = existing ? existing->writeRoot() : catalog;
    return joined(pdbPaths(infrastructure::rekordbox::PdbRowWriter(exportPdbOf(root))), rekordboxJoin(catalog));
}

void learnTwoTracks(SaveContext &ctx, const std::string &pioneer, const std::string &engine, const std::string &file)
{
    if (std::none_of(file.begin(), file.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
        return;
    }
    struct Learnt
    {
    };
    ctx.sharedForWholeSave<Learnt>("two-tracks:" + pioneer + "\n" + engine, [&] {
        auto &ask = askWhoseRow(ctx);
        const auto learn = [&](const auto &rows, const std::function<std::string(const std::string &)> &join) {
            std::vector<std::string> paths;
            for (const auto &[id, path] : rows) {
                try {
                    if (!path.empty()) {
                        paths.push_back(join(path));
                    }
                } catch (const std::exception &) {
                    // Not UTF-8: no accent to tell apart.
                }
            }
            infrastructure::paths::learnTwoTracks(paths, ask);
        };
        const auto each = [&](const std::function<void()> &library) {
            try {
                library();
            } catch (const std::exception &e) {
                ask.libraryNotRead = true;
                ctx.log().record(std::string("two tracks of almost one name: a library was not read: ") + e.what());
            }
        };
        each([&] {
            if (hasPdb(pioneer)) {
                const FormatWriteSession *existing = existingFormatWriteSession(ctx, "rekordbox", pioneer);
                learn(pdbPaths(infrastructure::rekordbox::PdbRowWriter(exportPdbOf(existing ? existing->writeRoot() : pioneer))),
                      rekordboxJoin(pioneer));
            }
        });
        each([&] {
            if (auto *writer = hasOneLibrary(pioneer) ? existingOneLibraryWriter(ctx, pioneer) : nullptr) {
                learn(writer->contentPaths(), rekordboxJoin(pioneer));
            } else if (hasOneLibrary(pioneer)) {
                learn(oneLibraryPathsOf(ctx, pioneer), rekordboxJoin(pioneer));
            }
        });
        each([&] {
            if (hasEngine(engine)) {
                const FormatWriteSession *existing = existingFormatWriteSession(ctx, "engine", engine);
                learn(existing ? enginePathsIn(existing->writeRoot(), infrastructure::ReadFor::Writing)
                               : enginePathsIn(engine, infrastructure::ReadFor::Reading),
                      engineJoin(engine));
            }
        });
        return std::make_unique<Learnt>();
    });
}

bool TrackRows::listedAnywhere() const
{
    using State = CatalogRows::State;
    return rekordbox.state == State::Listed || oneLibrary.state == State::Listed || engine.state == State::Listed;
}

bool TrackRows::unlisted() const
{
    const auto absent = [](const CatalogRows &rows) {
        return rows.state == CatalogRows::State::NotListed || rows.state == CatalogRows::State::NoCatalog;
    };
    return absent(rekordbox) && absent(oneLibrary) && absent(engine);
}

bool TrackRows::commentsDisagree() const
{
    std::set<std::string> held;
    for (const CatalogRows *rows : {&rekordbox, &oneLibrary, &engine}) {
        if (rows->state != CatalogRows::State::Listed) {
            continue;
        }
        for (const auto &comment : rows->comments) {
            const auto first = comment.find_first_not_of(" \t\r\n");
            held.insert(first == std::string::npos
                            ? std::string()
                            : comment.substr(first, comment.find_last_not_of(" \t\r\n") - first + 1));
        }
    }
    return held.size() > 1;
}

bool TrackRows::genresDisagree() const
{
    std::set<std::string> held;
    for (const CatalogRows *rows : {&rekordbox, &oneLibrary, &engine}) {
        if (rows->state == CatalogRows::State::Listed) {
            held.insert(rows->genres.begin(), rows->genres.end());
        }
    }
    return held.size() > 1;
}

std::set<std::string> TrackRows::besideNotTold() const
{
    std::set<std::string> formats;
    for (const auto &[format, rows] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rekordbox},
                                       std::pair<const char *, const CatalogRows *>{"onelibrary", &oneLibrary},
                                       std::pair<const char *, const CatalogRows *>{"engine", &engine}}) {
        if (rows->besideNotTold) {
            formats.insert(format);
        }
    }
    return formats;
}

std::string TrackRows::refusal() const
{
    using State = CatalogRows::State;
    for (const auto &[name, rows] : {std::pair<const char *, const CatalogRows *>{"export.pdb", &rekordbox},
                                     std::pair<const char *, const CatalogRows *>{"OneLibrary", &oneLibrary},
                                     std::pair<const char *, const CatalogRows *>{"Engine", &engine}}) {
        if (rows->state == State::Unwritable) {
            return catalogName(name).toStdString() + " is on the stick in a form Seabass does not write (an Engine 1.x library), "
                   + "so editing here would leave it saying something else";
        }
        if (rows->state == State::Ambiguous) {
            std::string spelled;
            for (const auto &s : rows->spellings) {
                spelled += (spelled.empty() ? "\"" : ", \"") + s + "\"";
            }
            return catalogName(name).toStdString() + " lists this file under more than one spelling of its path (" + spelled
                   + "), so Seabass cannot tell which row is the track and does not edit it";
        }
    }
    std::set<std::string> notTold;
    for (const auto &[format, rows] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rekordbox},
                                       std::pair<const char *, const CatalogRows *>{"onelibrary", &oneLibrary},
                                       std::pair<const char *, const CatalogRows *>{"engine", &engine}}) {
        if (rows->state == State::NotTold) {
            notTold.insert(format);
        }
    }
    if (!notTold.empty()) {
        // Its last full stop is the caller's, as everywhere here.
        QString advice = rowNotToldAdvice(QStringLiteral("make the change again"));
        advice.chop(1);
        return (rowNotToldWhy(notTold) + QStringLiteral(". ") + advice).toStdString();
    }
    if (!listedAnywhere()) {
        return "no catalog on the stick lists this file";
    }
    return {};
}

}  // namespace seabass::gui
