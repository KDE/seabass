// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/product_names.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <stdexcept>

#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *Label = "track-edit";

std::string exportPdbOf(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

std::string engineDbOf(const std::string &enginePath)
{
    return pathToUtf8(pathFromUtf8(enginePath) / "Database2" / "m.db");
}

// A catalog that will not say whether it is there is not a missing one: the
// field would go into the others only and be reported saved (#415).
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

// For the files to back up: apply() refuses what will not say, so a file
// that is not clearly gone is named.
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

QString fieldName(TrackField field)
{
    return field == TrackField::Rating ? QStringLiteral("rating") : QStringLiteral("comment");
}

std::string keyOf(const std::string &path)
{
    return application::normalizedPathKey(pathToUtf8(pathFromUtf8(path).lexically_normal()));
}

// A catalog's rows for the file whose key is `wanted`: `stored` are its
// (id, path as stored) pairs and `onStick` joins a stored path onto the
// stick the way that catalog's reader does.
template <typename Id>
CatalogRows match(const std::vector<std::pair<Id, std::string>> &stored, const std::string &wanted,
                  const std::function<std::string(const std::string &)> &onStick)
{
    CatalogRows rows;
    rows.state = CatalogRows::State::NotListed;
    std::set<std::string> spellings;
    for (const auto &[id, path] : stored) {
        if (path.empty() || keyOf(onStick(path)) != wanted) {
            continue;
        }
        spellings.insert(path);
        rows.ids.push_back(static_cast<std::int64_t>(id));
        rows.spelling = path;
    }
    if (spellings.size() > 1) {
        rows.state = CatalogRows::State::Ambiguous;
        rows.spellings.assign(spellings.begin(), spellings.end());
        rows.ids.clear();
        rows.spelling.clear();
    } else if (!spellings.empty()) {
        rows.state = CatalogRows::State::Listed;
    }
    return rows;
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

// Engine's track paths, read without touching the stick: from a copy
// when m.db is in WAL mode (its -shm would be written otherwise), straight
// from the file, read-only, when it keeps a rollback journal (measured:
// unchanged).
std::vector<std::pair<std::int64_t, std::string>> enginePathsUntouched(const std::string &engineRoot)
{
    const fs::path db = pathFromUtf8(engineRoot) / "Database2" / "m.db";
    if (infrastructure::isWalModeSqlite(db)) {
        const infrastructure::DatabaseReadCopy copy(db, fs::path("Database2") / "m.db");
        return infrastructure::engine::engineTrackPaths(pathToUtf8(copy.root()));
    }
    return infrastructure::engine::engineTrackPaths(engineRoot);
}

// As enginePathsUntouched(), with each row's comment, for the index. Not
// a save's own lookup: a save waits for it (#271).
std::vector<infrastructure::engine::EngineTrackRow> engineRowsUntouched(const std::string &engineRoot)
{
    const auto read = infrastructure::StickDatabaseRead::engine(engineRoot);
    return infrastructure::engine::engineTrackRows(read.rootUtf8());
}

std::vector<std::pair<std::int64_t, std::string>> pdbPaths(const infrastructure::rekordbox::PdbRowWriter &pdb)
{
    std::vector<std::pair<std::int64_t, std::string>> paths;
    for (const auto &row : pdb.trackPathRows()) {
        paths.emplace_back(row.id, row.filePath);
    }
    return paths;
}

CatalogRows pdbRows(const infrastructure::rekordbox::PdbRowWriter &pdb, const std::string &pioneer,
                    const std::string &filePath)
{
    return match(pdbPaths(pdb), keyOf(filePath), rekordboxJoin(pioneer));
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

QString catalogName(const char *catalog)
{
    if (std::string_view(catalog) == "engine" || std::string_view(catalog) == "Engine")
        return productName(domain::product_names::kEngineDj);
    return QString::fromLatin1(catalog);
}

// Why the rows a catalog has now are not the ones it had at staging, or
// empty when they are.
QString drifted(const char *catalog, const CatalogRows &then, const CatalogRows &now, const QString &title)
{
    using State = CatalogRows::State;
    const QString name = catalogName(catalog);
    if (now.state == State::Ambiguous) {
        return QStringLiteral("%1 now lists \"%2\" under more than one spelling of its path, so Seabass cannot tell "
                              "which row is the track. Nothing was written.")
            .arg(name, title);
    }
    if (then.state == State::Listed) {
        if (now.state != State::Listed) {
            return QStringLiteral("%1 no longer lists \"%2\", which it did when the edit was made, so no catalog was "
                                  "written: they would disagree. Show the track again and redo the edit.")
                .arg(name, title);
        }
        if (now.spelling != then.spelling || now.ids.size() != then.ids.size()) {
            return QStringLiteral("%1 lists \"%2\" differently from when the edit was made, so no catalog was "
                                  "written. Show the track again and redo the edit.")
                .arg(name, title);
        }
        return {};
    }
    if (now.state == State::Listed) {
        return QStringLiteral("%1 lists \"%2\" now and did not when the edit was made, so no catalog was written. "
                              "Show the track again and redo the edit.")
            .arg(name, title);
    }
    return {};
}

}  // namespace

bool TrackRows::listedAnywhere() const
{
    using State = CatalogRows::State;
    return rekordbox.state == State::Listed || oneLibrary.state == State::Listed || engine.state == State::Listed;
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
    if (!listedAnywhere()) {
        return "no catalog on the stick lists this file";
    }
    return {};
}

namespace
{
// Every row of one catalog, with its path's key, and the rows by key.
struct IndexedCatalog
{
    bool present = false;
    std::vector<std::pair<std::int64_t, std::string>> rows;
    std::vector<std::string> comments;
    std::vector<std::optional<int>> ratings;
    std::vector<bool> ratingsReadable;
    std::unordered_map<std::string, std::vector<std::size_t>> byKey;

    void add(std::int64_t id, const std::string &stored, const std::function<std::string(const std::string &)> &join,
             const std::string &comment, std::optional<int> rating, bool ratingReadable = true)
    {
        if (stored.empty()) {
            return;
        }
        byKey[keyOf(join(stored))].push_back(rows.size());
        rows.emplace_back(id, stored);
        comments.push_back(comment);
        ratings.push_back(rating);
        ratingsReadable.push_back(ratingReadable);
    }

    CatalogRows find(const std::string &wanted) const
    {
        if (!present) {
            return {};
        }
        CatalogRows out;
        out.state = CatalogRows::State::NotListed;
        const auto it = byKey.find(wanted);
        if (it == byKey.end()) {
            return out;
        }
        std::set<std::string> spellings;
        for (const std::size_t i : it->second) {
            spellings.insert(rows[i].second);
            out.ids.push_back(rows[i].first);
            out.comments.push_back(comments[i]);
            out.ratings.push_back(ratings[i]);
            out.ratingsReadable = out.ratingsReadable && ratingsReadable[i];
            out.spelling = rows[i].second;
        }
        if (spellings.size() > 1) {
            out.state = CatalogRows::State::Ambiguous;
            out.spellings.assign(spellings.begin(), spellings.end());
            out.ids.clear();
            out.comments.clear();
            out.ratings.clear();
            out.spelling.clear();
        } else {
            out.state = CatalogRows::State::Listed;
        }
        return out;
    }
};
}  // namespace

struct StickPathIndex::Data
{
    IndexedCatalog rekordbox;
    IndexedCatalog oneLibrary;
    IndexedCatalog engine;
    bool engineUnwritable = false;
    std::map<std::int64_t, std::optional<infrastructure::rekordbox::PdbRowWriter::TrackCommentCapacity>> comments;
};

StickPathIndex buildStickPathIndex(const QString &pioneerRoot, const QString &enginePath)
{
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string engine = enginePath.toStdString();
    StickPathIndex index;
    index.pioneerRoot = pioneerRoot;
    index.enginePath = enginePath;
    auto built = std::make_shared<StickPathIndex::Data>();
    auto &data = *built;
    const auto join = rekordboxJoin(pioneer);
    // Each catalog's failure says which catalog it was.
    const auto reading = [](const char *catalog, const std::function<void()> &read) {
        try {
            read();
        } catch (const std::exception &e) {
            throw StickReadError(catalog, e.what());
        } catch (...) {
            throw StickReadError(catalog, "unknown error");
        }
    };
    // Copies a crashed run left behind, before this read makes its own.
    infrastructure::removeStaleReadCopies();
    bool pdbThere = false;
    reading("export.pdb", [&] { pdbThere = hasPdb(pioneer); });
    if (pdbThere) {
        reading("export.pdb", [&] {
            data.rekordbox.present = true;
            const infrastructure::rekordbox::PdbRowWriter pdb(exportPdbOf(pioneer));
            for (const auto &row : pdb.trackPathRows()) {
                // The reader's rule: a rating byte of 0 is no stars.
                data.rekordbox.add(row.id, row.filePath, join, row.commentText,
                                   row.ratingByte > 0 ? std::optional<int>(row.ratingByte) : std::nullopt);
                data.comments[row.id] = row.comment;
            }
        });
    }
    if (hasOneLibrary(pioneer)) {
        reading("OneLibrary database", [&] {
            data.oneLibrary.present = true;
            for (const auto &row : infrastructure::onelibrary::oneLibraryContentRows(pioneer)) {
                data.oneLibrary.add(row.id, row.path, join, row.comment, row.rating, row.ratingReadable);
            }
        });
    }
    bool engineThere = false;
    reading("Engine library", [&] { engineThere = hasEngine(engine); });
    if (engineThere) {
        reading("Engine library", [&] {
            data.engine.present = true;
            const auto engineJoined = engineJoin(engine);
            for (const auto &row : engineRowsUntouched(engine)) {
                data.engine.add(row.id, row.path, engineJoined, row.comment, row.rating);
            }
        });
    }
    reading("Engine library", [&] { data.engineUnwritable = hasEngine1x(pioneer, engine); });
    index.m_data = std::move(built);
    return index;
}

TrackRows StickPathIndex::rowsFor(const std::string &filePath) const
{
    TrackRows rows;
    if (!m_data) {
        return rows;
    }
    const std::string wanted = keyOf(filePath);
    rows.rekordbox = m_data->rekordbox.find(wanted);
    rows.oneLibrary = m_data->oneLibrary.find(wanted);
    rows.engine = m_data->engine.find(wanted);
    if (m_data->engineUnwritable) {
        rows.engine = {};
        rows.engine.state = CatalogRows::State::Unwritable;
    }
    return rows;
}

CommentLimit StickPathIndex::limitFor(const TrackRows &rows) const
{
    CommentLimit limit;
    if (!m_data || rows.rekordbox.state != CatalogRows::State::Listed) {
        return limit;
    }
    for (const auto id : rows.rekordbox.ids) {
        const auto it = m_data->comments.find(id);
        const auto capacity = it == m_data->comments.end() ? std::nullopt : it->second;
        const std::size_t units = capacity ? capacity->units : 0;
        limit.units = limit.limited ? std::min(limit.units, units) : units;
        limit.asciiOnly = limit.asciiOnly || (capacity && !capacity->utf16);
        // A row the writer does not rebuild takes no comment at all, and
        // the reason says so rather than "no room" (#108).
        limit.unwritable = limit.unwritable || !capacity;
        limit.limited = true;
    }
    limit.reason = limitReason(limit);
    return limit;
}

TrackRows findTrackRows(const QString &pioneerRoot, const QString &enginePath, const std::string &filePath)
{
    return buildStickPathIndex(pioneerRoot, enginePath).rowsFor(filePath);
}

QString unreadableRatingNote(const QString &name)
{
    return name
        + QStringLiteral(" was left alone: OneLibrary holds a rating for it that Seabass cannot read. ")
        + chooseAnewAdvice();
}

QString trackFieldChangeId(TrackField field, const std::string &filePath)
{
    return QStringLiteral("addcue:track-") + fieldName(field) + QLatin1Char(':')
           + QString::fromStdString(keyOf(filePath));
}

TrackFieldEditChange::TrackFieldEditChange(QString pioneerRoot, QString enginePath, std::string filePath,
                                           std::string title, TrackFieldValue value, TrackRows rows)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)),
      m_filePath(std::move(filePath)),
      m_title(std::move(title)),
      m_value(std::move(value)),
      m_rows(std::move(rows))
{
}

QString TrackFieldEditChange::id() const
{
    return trackFieldChangeId(m_value.field, m_filePath);
}

QString TrackFieldEditChange::owner() const
{
    return QStringLiteral("addcue");
}

QString TrackFieldEditChange::subject() const
{
    return QString::fromStdString(m_title.empty() ? pathToUtf8(pathFromUtf8(m_filePath).filename()) : m_title);
}

QString TrackFieldEditChange::description() const
{
    if (m_value.field == TrackField::Rating) {
        if (!m_value.rating) {
            return QStringLiteral("Clear the rating of \"%1\"").arg(subject());
        }
        return QStringLiteral("Rate \"%1\" %2 star%3")
            .arg(subject())
            .arg(*m_value.rating)
            .arg(*m_value.rating == 1 ? QString() : QStringLiteral("s"));
    }
    if (m_value.text.empty()) {
        return QStringLiteral("Clear the comment on \"%1\"").arg(subject());
    }
    return QStringLiteral("Change the comment on \"%1\"").arg(subject());
}

QString TrackFieldEditChange::unit() const
{
    return QStringLiteral("tracks");
}

QString TrackFieldEditChange::verb() const
{
    return QStringLiteral("edited");
}

// A track's rating and its comment are one edit of the track: a cancel
// keeps them together.
QStringList TrackFieldEditChange::unitKeys() const
{
    return {QStringLiteral("track-edit:") + QString::fromStdString(keyOf(m_filePath))};
}

QStringList TrackFieldEditChange::formatsTouched() const
{
    using State = CatalogRows::State;
    QStringList formats;
    if (m_rows.rekordbox.state == State::Listed) {
        formats << QStringLiteral("rekordbox");
    }
    if (m_rows.oneLibrary.state == State::Listed) {
        formats << QStringLiteral("onelibrary");
    }
    if (m_rows.engine.state == State::Listed) {
        formats << QStringLiteral("engine");
    }
    return formats;
}

// Every catalog that listed the file when the edit was staged, before
// anything is written.
std::vector<BackupTarget> TrackFieldEditChange::filesToBackup(SaveContext &ctx) const
{
    (void)ctx;
    using State = CatalogRows::State;
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    if (m_rows.rekordbox.state == State::Listed && !pioneer.empty() && mayBeThere(exportPdbOf(pioneer))) {
        targets.push_back({exportPdbOf(pioneer), Label});
    }
    if (m_rows.oneLibrary.state == State::Listed && hasOneLibrary(pioneer)) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
    }
    if (m_rows.engine.state == State::Listed && !m_enginePath.isEmpty()
        && mayBeThere(engineDbOf(m_enginePath.toStdString()))) {
        targets.push_back({engineDbOf(m_enginePath.toStdString()), Label});
    }
    return targets;
}

// The rating or the comment, for the rekordbox baseline's origin ledger.
// A rating is recorded as Seabass's, so Sync after Rekordbox Export knows
// who wrote it; 0 is "no stars". A comment is recorded as the value
// rekordbox's side now holds (the record keeps no origin for comments),
// so a later export that brings back rekordbox's older comment differs
// from it and Sync asks rather than copying it over the edit (#108).
std::vector<RekordboxWrite> TrackFieldEditChange::rekordboxWrites() const
{
    if (!m_wroteRekordboxSide) {
        return {};
    }
    RekordboxWrite write;
    write.filePath = m_filePath;
    if (m_value.field == TrackField::Rating) {
        write.rating = m_value.rating.value_or(0);
    } else {
        write.comment = m_value.text;
    }
    return {std::move(write)};
}

namespace
{
struct TrackEditCount
{
    int edits = 0;
};
constexpr const char *CountKey = "track-edit:count";
struct OneLibraryPathsRead
{
    std::vector<std::pair<int64_t, std::string>> rows;
};
constexpr const char *OneLibraryPathsKey = "track-edit:onelibrary-paths";
struct EnginePathsRead
{
    std::vector<std::pair<std::int64_t, std::string>> rows;
};
constexpr const char *EnginePathsKey = "track-edit:engine-paths:";
// The stick as the save found it, read once for the whole save by the
// reader Browse staged the edits from, so the values compared were read
// the same way. An empty error: read; otherwise why it could not be.
struct StickAsFound
{
    StickPathIndex index;
    std::string error;
};
constexpr const char *StickAsFoundKey = "track-edit:as-found:";

// Whether a catalog that listed the file no longer does, or not by one
// spelling (#425): nothing to show the edit against, so it is only named.
bool lost(const CatalogRows &then, const CatalogRows &now)
{
    return now.state == CatalogRows::State::Ambiguous
        || (then.state == CatalogRows::State::Listed && now.state == CatalogRows::State::NotListed);
}

// Whether it lists the file, in other rows than when the edit was staged:
// their values were not the ones shown.
bool listsOtherRows(const CatalogRows &then, const CatalogRows &now)
{
    if (now.state != CatalogRows::State::Listed) {
        return false;
    }
    return then.state != CatalogRows::State::Listed || then.spelling != now.spelling
        || std::set<std::int64_t>(then.ids.begin(), then.ids.end())
               != std::set<std::int64_t>(now.ids.begin(), now.ids.end());
}

// Whether `field` holds the same in each row `now` lists as in the row of
// the same id `then` listed (#424). A catalog that lists the file
// differently now is told of before this (lost(), listsOtherRows());
// a row whose staged value was not read (rows not taken from the index)
// is not compared.
bool sameSinceStaged(const CatalogRows &then, const CatalogRows &now, TrackField field, const TrackFieldValue &target)
{
    if (then.state != CatalogRows::State::Listed || now.state != CatalogRows::State::Listed) {
        return true;
    }
    for (std::size_t i = 0; i < then.ids.size(); ++i) {
        const auto at = std::find(now.ids.begin(), now.ids.end(), then.ids[i]);
        if (at == now.ids.end()) {
            continue;
        }
        const auto j = static_cast<std::size_t>(at - now.ids.begin());
        if (field == TrackField::Rating) {
            if (i >= then.ratings.size() || j >= now.ratings.size()) {
                continue;
            }
            // Set on the player to what the edit writes: nothing is lost.
            if (now.ratings[j] != then.ratings[i] && now.ratings[j] != target.rating) {
                return false;
            }
        } else {
            if (i >= then.comments.size() || j >= now.comments.size()) {
                continue;
            }
            if (now.comments[j] != then.comments[i] && now.comments[j] != target.text) {
                return false;
            }
        }
    }
    return true;
}
}  // namespace

void TrackFieldEditChange::beforeSave(SaveContext &ctx)
{
    ++ctx.sharedForWholeSave<TrackEditCount>(CountKey, [] { return std::make_unique<TrackEditCount>(); }).edits;
    m_sinceStaged = 0;
    m_listingNote.clear();
    m_oneLibraryAsFound.reset();
    const StickAsFound &found = ctx.sharedForWholeSave<StickAsFound>(
        StickAsFoundKey + application::normalizedPathKey(m_pioneerRoot.toStdString()) + "|"
            + application::normalizedPathKey(m_enginePath.toStdString()),
        [&] {
            auto read = std::make_unique<StickAsFound>();
            try {
                read->index = buildStickPathIndex(m_pioneerRoot, m_enginePath);
            } catch (const std::exception &e) {
                read->error = e.what();
            } catch (...) {
                read->error = "unknown error";
            }
            return read;
        });
    if (!found.error.empty()) {
        m_sinceStaged = 2;
        return;
    }
    const TrackRows now = found.index.rowsFor(m_filePath);
    if (now.oneLibrary.state != CatalogRows::State::NoCatalog) {
        m_oneLibraryAsFound = now.oneLibrary;
    }
    const TrackField field = m_value.field;
    // Where each library lists the file, before what it holds there. A
    // library gone from the stick, or one Seabass does not write, stays
    // apply()'s to refuse.
    struct Listing
    {
        const char *format;
        const CatalogRows &then;
        const CatalogRows &now;
    };
    const Listing listings[] = {{"rekordbox", m_rows.rekordbox, now.rekordbox},
                                {"onelibrary", m_rows.oneLibrary, now.oneLibrary},
                                {"engine", m_rows.engine, now.engine}};
    for (const Listing &at : listings) {
        if (lost(at.then, at.now)) {
            m_sinceStaged = 3;
            m_listingNote = (at.now.state == CatalogRows::State::Ambiguous
                                 ? QStringLiteral("%1 was left alone: %2 lists it under more than one spelling of its "
                                                  "path, so Seabass cannot tell which one is the track. Open Browse "
                                                  "Library again to see what it holds.")
                                 : QStringLiteral("%1 was left alone: %2 no longer lists it. Open Browse Library again "
                                                  "to see what it holds."))
                                .arg(subject(), formatLabel(at.format));
            return;
        }
    }
    for (const Listing &at : listings) {
        if (listsOtherRows(at.then, at.now)) {
            m_sinceStaged = 1;
            m_listingNote = QStringLiteral("%1 was left alone: %2 lists it differently from when you chose its %3. %4")
                                .arg(subject(), formatLabel(at.format), fieldName(field), chooseAnewAdvice());
            return;
        }
    }
    // Not known to be "no rating", so not taken for the value chosen
    // against, nor for a change that could be shown beside it. One that was
    // already there when the edit was made is what the user rated over.
    if (field == TrackField::Rating && !now.oneLibrary.ratingsReadable && m_rows.oneLibrary.ratingsReadable) {
        m_sinceStaged = 4;
        m_listingNote = unreadableRatingNote(subject());
        return;
    }
    if (!sameSinceStaged(m_rows.rekordbox, now.rekordbox, field, m_value)
        || !sameSinceStaged(m_rows.oneLibrary, now.oneLibrary, field, m_value)
        || !sameSinceStaged(m_rows.engine, now.engine, field, m_value)) {
        m_sinceStaged = 1;
        return;
    }
    // The room for a comment can have shrunk since it was typed. Found by
    // the writer it would fail the save, and every save after it.
    if (field == TrackField::Comment) {
        if (const QString why = commentNoLongerFits(m_value.text, found.index.limitFor(now)); !why.isEmpty()) {
            m_sinceStaged = 4;
            m_listingNote = subject() + QStringLiteral(" was left alone: its new comment can no longer be written. ") + why;
        }
    }
}

ChangeOutcome TrackFieldEditChange::apply(SaveContext &ctx)
{
    using State = CatalogRows::State;
    m_wroteRekordboxSide = false;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    const bool rating = m_value.field == TrackField::Rating;
    if (rating && m_value.rating && (*m_value.rating < 1 || *m_value.rating > 5)) {
        return ChangeOutcome::failure(QStringLiteral("A rating is 1 to 5 stars."));
    }
    // How many track edits this save holds: the write sessions take it
    // as their hint, so a batch goes through one scratch copy and one
    // replace of each database.
    const int hint = std::max(
        1, ctx.sharedForWholeSave<TrackEditCount>(CountKey, [] { return std::make_unique<TrackEditCount>(); }).edits);
    const QString title = subject();
    if (m_sinceStaged != 0) {
        // Changed on the stick since it was staged, or not readable again
        // to tell (#424): written, it would replace what the player set.
        // Or listed differently, or not any more, by a library (#425).
        const SinceStaged since = m_sinceStaged == 1 ? SinceStaged::Changed : SinceStaged::Unreadable;
        if (!m_listingNote.isEmpty()) {
            ctx.addSummaryNote(m_listingNote);
            ctx.log().record(std::string(Label) + ": " + m_listingNote.toStdString());
            return ChangeOutcome::leaveAlone(leftAloneReason(since));
        }
        ctx.addSummaryNote(changedSinceStagedNote(title.toStdString(), fieldName(m_value.field), since));
        ctx.log().record(std::string(Label) + ": left \"" + title.toStdString() + "\" alone: its "
                         + fieldName(m_value.field).toStdString()
                         + (since == SinceStaged::Changed ? " changed on the stick after it was staged"
                                                          : " could not be read again at Save"));
        return ChangeOutcome::leaveAlone(leftAloneReason(since));
    }
    QStringList written;
    try {
        // OneLibrary first, then Engine, then export.pdb. Each is put back
        // by the save's rollback when a later one fails, so the order
        // decides only which failure is met first; export.pdb's write is
        // a whole-file replace onto the stick, the one most likely to meet
        // a stick that is full or gone, so it goes last and a failure
        // there has the most to roll back rather than the least.
        // A catalog that did not list the file when the edit was staged
        // is only looked at, read-only, to see that it still does not: it
        // is not opened for writing, backed up for this change, or put
        // through a write session (which would copy it back unchanged).
        if (hasEngine1x(pioneer, engine)) {
            return ChangeOutcome::failure(
                QStringLiteral("The stick has an Engine 1.x library, which Seabass does not write, so \"%1\" was not "
                               "edited in any catalog: they would disagree.")
                    .arg(title));
        }
        if (m_rows.oneLibrary.state == State::Listed) {
            if (!hasOneLibrary(pioneer)) {
                return ChangeOutcome::failure(
                    QStringLiteral("OneLibrary is no longer on the stick, so no catalog was written."));
            }
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            const CatalogRows now = match(writer.contentPaths(), keyOf(m_filePath), rekordboxJoin(pioneer));
            if (const QString why = drifted("OneLibrary", m_rows.oneLibrary, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
            // By the catalog's own spelling: its rows, and only them.
            const std::string path = rekordboxJoin(pioneer)(now.spelling);
            if (rating) {
                writer.writeAnnotationForPath(path, m_value.rating.value_or(0), std::nullopt);
            } else {
                writer.writeAnnotationForPath(path, std::nullopt, m_value.text);
            }
            written << QStringLiteral("OneLibrary");
        } else if (hasOneLibrary(pioneer)) {
            // Read once for the whole save, however many tracks it edits:
            // each read is a copy of the database (see oneLibraryContentPaths).
            // The look before the save read it already (#424): that read
            // is the one used.
            const auto read = [&]() -> CatalogRows {
                if (m_oneLibraryAsFound) {
                    return *m_oneLibraryAsFound;
                }
                const auto &paths = ctx.sharedForWholeSave<OneLibraryPathsRead>(OneLibraryPathsKey, [&] {
                    auto rows = std::make_unique<OneLibraryPathsRead>();
                    rows->rows = infrastructure::onelibrary::oneLibraryContentPaths(pioneer);
                    return rows;
                });
                return match(paths.rows, keyOf(m_filePath), rekordboxJoin(pioneer));
            };
            const CatalogRows now = read();
            if (const QString why = drifted("OneLibrary", m_rows.oneLibrary, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
        }
        if (m_rows.engine.state == State::Listed) {
            if (!hasEngine(engine)) {
                return ChangeOutcome::failure(
                    QStringLiteral("Engine's library is no longer on the stick, so no catalog was written."));
            }
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, hint, Label);
            const CatalogRows now =
                match(infrastructure::engine::engineTrackPaths(session.writeRoot()), keyOf(m_filePath), engineJoin(engine));
            if (const QString why = drifted("Engine", m_rows.engine, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
            infrastructure::engine::LibdjinteropEngineCueWriter writer(session.writeRoot());
            for (const auto id : now.ids) {
                if (rating) {
                    writer.writeRating(std::to_string(id), m_value.rating);
                } else {
                    writer.writeAnnotation(std::to_string(id), std::nullopt, m_value.text);
                }
            }
            session.noteItemApplied();
            written << productName(domain::product_names::kEngineDj);
        } else if (hasEngine(engine)) {
            // Engine untouched by this save so far is read once for the
            // whole save, as OneLibrary is above: a WAL-mode m.db is copied
            // for each read (#108). Once a change of this save writes
            // Engine, its session's copy is what is read, afresh.
            const FormatWriteSession *existing = existingFormatWriteSession(ctx, "engine", engine);
            const auto untouched = [&]() -> const std::vector<std::pair<std::int64_t, std::string>> & {
                return ctx
                    .sharedForWholeSave<EnginePathsRead>(std::string(EnginePathsKey) + engine, [&] {
                        auto read = std::make_unique<EnginePathsRead>();
                        read->rows = enginePathsUntouched(engine);
                        return read;
                    })
                    .rows;
            };
            const CatalogRows now = existing
                ? match(enginePathsUntouched(existing->writeRoot()), keyOf(m_filePath), engineJoin(engine))
                : match(untouched(), keyOf(m_filePath), engineJoin(engine));
            if (const QString why = drifted("Engine", m_rows.engine, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
        }
        if (m_rows.rekordbox.state == State::Listed) {
            if (!hasPdb(pioneer)) {
                return ChangeOutcome::failure(
                    QStringLiteral("export.pdb is no longer on the stick, so no catalog was written."));
            }
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, hint, Label);
            infrastructure::rekordbox::PdbRowWriter pdb(exportPdbOf(session.writeRoot()));
            const CatalogRows now = pdbRows(pdb, pioneer, m_filePath);
            if (const QString why = drifted("export.pdb", m_rows.rekordbox, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
            for (const auto id : now.ids) {
                const auto row = static_cast<uint32_t>(id);
                if (rating) {
                    // 0 is how export.pdb says "no stars": the byte has no
                    // other value for it.
                    pdb.setTrackRating(row, m_value.rating.value_or(0));
                } else {
                    std::string refusal;
                    if (!pdb.setTrackComment(row, m_value.text, &refusal)) {
                        return ChangeOutcome::failure(
                            QStringLiteral("The comment on \"%1\" cannot be written into export.pdb: %2.")
                                .arg(title, QString::fromStdString(refusal.empty() ? "its row has gone" : refusal)));
                    }
                }
            }
            if (!pdb.commit()) {
                return ChangeOutcome::failure(QStringLiteral("Could not write export.pdb."));
            }
            session.noteItemApplied();
            // The origin ledger records export.pdb's ratings and comments
            // (the rekordbox baseline is read from it), so only a value
            // that reached export.pdb is reported.
            m_wroteRekordboxSide = true;
            written << QStringLiteral("export.pdb");
        } else if (hasPdb(pioneer)) {
            const FormatWriteSession *existing = existingFormatWriteSession(ctx, "rekordbox", pioneer);
            const infrastructure::rekordbox::PdbRowWriter pdb(exportPdbOf(existing ? existing->writeRoot() : pioneer));
            const CatalogRows now = pdbRows(pdb, pioneer, m_filePath);
            if (const QString why = drifted("export.pdb", m_rows.rekordbox, now, title); !why.isEmpty()) {
                return ChangeOutcome::failure(why);
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QStringLiteral("Could not write the %1 of \"%2\": %3")
                                          .arg(fieldName(m_value.field), title, QString::fromUtf8(e.what())));
    } catch (...) {
        return ChangeOutcome::failure(
            QStringLiteral("Could not write the %1 of \"%2\".").arg(fieldName(m_value.field), title));
    }
    if (written.isEmpty()) {
        // Staging refuses a track no catalog lists, and a catalog that
        // listed it and does not now fails above: this is only reached
        // when the stick lost all of them at once.
        return ChangeOutcome::failure(
            QStringLiteral("No catalog on the stick lists \"%1\" any more, so nothing was written.").arg(title));
    }
    ctx.log().record(std::string(Label) + ": " + description().toStdString() + " in "
                     + written.join(QStringLiteral(", ")).toStdString());
    return ChangeOutcome::success();
}

std::string limitReason(const CommentLimit &limit)
{
    if (!limit.limited) {
        return {};
    }
    if (limit.unwritable) {
        return "export.pdb keeps this track's row in a form Seabass does not rewrite, so its comment cannot be "
               "written here.";
    }
    return limit.units == 0
        ? "export.pdb has no room for a comment on this track."
        : "export.pdb has room for " + std::to_string(limit.units) + " characters in this track's comment"
              + (limit.asciiOnly ? ", plain ASCII only (no accented letters)." : ".");
}

CommentLimit commentLimitFor(const QString &pioneerRoot, const TrackRows &rows)
{
    if (rows.rekordbox.state != CatalogRows::State::Listed) {
        return {};
    }
    try {
        return buildStickPathIndex(pioneerRoot, QString()).limitFor(rows);
    } catch (const std::exception &e) {
        CommentLimit limit;
        limit.limited = true;
        limit.reason = std::string("export.pdb could not be read, so the comment cannot be changed: ") + e.what();
        return limit;
    }
}

TrackLookup lookUpTrack(const QString &pioneerRoot, const QString &enginePath, const std::string &filePath)
{
    TrackLookup lookup;
    lookup.filePath = filePath;
    try {
        const StickPathIndex index = buildStickPathIndex(pioneerRoot, enginePath);
        lookup.rows = index.rowsFor(filePath);
        lookup.limit = index.limitFor(lookup.rows);
        lookup.error = lookup.rows.refusal();
    } catch (const StickReadError &e) {
        lookup.error = "Seabass could not read the " + e.catalog() + " on this stick";
    } catch (...) {
        lookup.error = "Seabass could not read this stick";
    }
    return lookup;
}

std::string commentLimitRefusal(const std::string &comment, const CommentLimit &limit)
{
    if (!limit.limited) {
        return {};
    }
    return infrastructure::rekordbox::PdbRowWriter::trackCommentRefusal(
        comment, infrastructure::rekordbox::PdbRowWriter::TrackCommentCapacity{limit.units, !limit.asciiOnly});
}

QString commentNoLongerFits(const std::string &comment, const CommentLimit &limit)
{
    if (!limit.limited) {
        return {};
    }
    const QString library = formatLabel("rekordbox");
    if (limit.unwritable) {
        return QStringLiteral("%1 keeps this track in a form Seabass does not rewrite, so its comment stays as it is.")
            .arg(library);
    }
    if (commentLimitRefusal(comment, limit).empty()) {
        return {};
    }
    const QString text = QString::fromStdString(comment);
    if (limit.units == 0) {
        return QStringLiteral("%1 has no room left for a comment on this track.").arg(library);
    }
    if (static_cast<std::size_t>(text.size()) > limit.units) {
        return QStringLiteral("%1 now has room for %2 characters in this track's comment, and yours has %3. Choose a "
                              "shorter one.")
            .arg(library)
            .arg(limit.units)
            .arg(text.size());
    }
    return QStringLiteral("%1 now takes only plain letters in this track's comment. Choose one without accents or "
                          "other special characters.")
        .arg(library);
}

}  // namespace seabass::gui
