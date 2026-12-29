// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/product_names.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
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
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "track-edit";

QString fieldName(TrackField field)
{
    switch (field) {
    case TrackField::Rating:
        return QStringLiteral("rating");
    case TrackField::Comment:
        return QStringLiteral("comment");
    case TrackField::Genre:
        break;
    }
    return QStringLiteral("genre");
}

// Engine's rows with their comments, for the index, without touching the
// stick. Not a save's own lookup: a save waits for it (#271).
std::vector<infrastructure::engine::EngineTrackRow> engineRowsUntouched(const std::string &engineRoot)
{
    const auto read = infrastructure::StickDatabaseRead::engine(engineRoot);
    return infrastructure::engine::engineTrackRows(read.rootUtf8());
}

// A path on the stick, in the one form two of them are compared in.
std::string onStickSpelling(const std::string &path)
{
    return pathToUtf8(pathFromUtf8(path).lexically_normal());
}

// Two spellings under one path key that are not one file: false where the
// stick says so, nullopt where it cannot tell (#479). Asked when the index
// is built, so a track shown needs no look at the stick; the pairs that are
// one file, nearly all, are not kept.
using WhoseRows = std::map<std::pair<std::string, std::string>, std::optional<bool>>;
std::pair<std::string, std::string> inOrder(const std::string &a, const std::string &b)
{
    return a < b ? std::pair(a, b) : std::pair(b, a);
}

// Every row of one catalog, with its path's key, and the rows by key.
struct IndexedCatalog
{
    bool present = false;
    std::vector<std::pair<std::int64_t, std::string>> rows;
    std::vector<std::string> onStick;  // each row's path, as onStickSpelling() has it
    std::vector<std::string> comments;
    std::vector<std::optional<int>> ratings;
    std::vector<bool> ratingsReadable;
    std::vector<std::string> genres;
    std::vector<bool> genresReadable;
    std::unordered_map<std::string, std::vector<std::size_t>> byKey;

    void add(std::int64_t id, const std::string &stored, const std::function<std::string(const std::string &)> &join,
             const std::string &comment, std::optional<int> rating, bool ratingReadable, const std::string &genre,
             bool genreReadable)
    {
        if (stored.empty()) {
            return;
        }
        onStick.push_back(onStickSpelling(join(stored)));
        byKey[application::normalizedPathKey(onStick.back())].push_back(rows.size());
        rows.emplace_back(id, stored);
        comments.push_back(comment);
        ratings.push_back(rating);
        ratingsReadable.push_back(ratingReadable);
        genres.push_back(genre);
        genresReadable.push_back(genreReadable);
    }

    CatalogRows find(const std::string &file, const WhoseRows &whose) const
    {
        if (!present) {
            return {};
        }
        CatalogRows out;
        out.state = CatalogRows::State::NotListed;
        const auto it = byKey.find(application::normalizedPathKey(file));
        if (it == byKey.end()) {
            return out;
        }
        std::set<std::string> spellings;
        bool notTold = false;
        for (const std::size_t i : it->second) {
            if (const auto other = whose.find(inOrder(onStick[i], file)); other != whose.end()) {
                notTold = notTold || !other->second;
                continue;
            }
            spellings.insert(rows[i].second);
            out.ids.push_back(rows[i].first);
            out.comments.push_back(comments[i]);
            out.ratings.push_back(ratings[i]);
            out.ratingsReadable = out.ratingsReadable && ratingsReadable[i];
            out.genres.push_back(genres[i]);
            out.genresReadable = out.genresReadable && genresReadable[i];
            out.spelling = rows[i].second;
        }
        if (spellings.size() > 1) {
            out.state = CatalogRows::State::Ambiguous;
            out.spellings.assign(spellings.begin(), spellings.end());
            out.ids.clear();
            out.comments.clear();
            out.ratings.clear();
            out.genres.clear();
            out.spelling.clear();
        } else if (!spellings.empty()) {
            out.state = CatalogRows::State::Listed;
            out.besideNotTold = notTold;
        } else if (notTold) {
            out.state = CatalogRows::State::NotTold;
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
    WhoseRows whose;
    std::map<std::int64_t, std::optional<infrastructure::rekordbox::PdbRowWriter::TrackCommentCapacity>> comments;
    std::vector<std::string> genreNames;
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
                                   row.ratingByte > 0 ? std::optional<int>(row.ratingByte) : std::nullopt, true,
                                   row.genre, row.genreReadable);
                data.comments[row.id] = row.comment;
            }
        });
    }
    if (hasOneLibrary(pioneer)) {
        reading("OneLibrary database", [&] {
            data.oneLibrary.present = true;
            for (const auto &row : infrastructure::onelibrary::oneLibraryContentRows(pioneer)) {
                data.oneLibrary.add(row.id, row.path, join, row.comment, row.rating, row.ratingReadable, row.genre,
                                    row.genreReadable);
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
                data.engine.add(row.id, row.path, engineJoined, row.comment, row.rating, true, row.genre, true);
            }
        });
    }
    reading("Engine library", [&] { data.engineUnwritable = hasEngine1x(pioneer, engine); });
    // Only where a key has more than one spelling is there anything to ask.
    std::unordered_map<std::string, std::set<std::string>> spellings;
    for (const IndexedCatalog *catalog : {&data.rekordbox, &data.oneLibrary, &data.engine}) {
        for (const auto &[key, rows] : catalog->byKey) {
            for (const std::size_t i : rows) {
                spellings[key].insert(catalog->onStick[i]);
            }
        }
    }
    infrastructure::paths::FolderNames folders;
    for (const auto &[key, spelled] : spellings) {
        for (auto one = spelled.begin(); one != spelled.end(); ++one) {
            for (auto other = std::next(one); other != spelled.end(); ++other) {
                if (const std::optional<bool> same = infrastructure::paths::isRowOfFile(*one, *other, folders);
                    same != std::optional<bool>(true)) {
                    data.whose.emplace(inOrder(*one, *other), same);
                }
            }
        }
    }
    {
        std::set<std::string> names;
        for (const IndexedCatalog *catalog : {&data.rekordbox, &data.oneLibrary, &data.engine}) {
            for (std::size_t i = 0; i < catalog->genres.size(); ++i) {
                if (catalog->genresReadable[i] && !catalog->genres[i].empty()) {
                    names.insert(catalog->genres[i]);
                }
            }
        }
        data.genreNames.assign(names.begin(), names.end());
        std::stable_sort(data.genreNames.begin(), data.genreNames.end(), [](const std::string &a, const std::string &b) {
            return QString::fromStdString(a).compare(QString::fromStdString(b), Qt::CaseInsensitive) < 0;
        });
    }
    index.m_data = std::move(built);
    return index;
}

const std::vector<std::string> &StickPathIndex::genreNames() const
{
    static const std::vector<std::string> none;
    return m_data ? m_data->genreNames : none;
}

TrackRows StickPathIndex::rowsFor(const std::string &filePath) const
{
    TrackRows rows;
    if (!m_data) {
        return rows;
    }
    const std::string file = onStickSpelling(filePath);
    rows.rekordbox = m_data->rekordbox.find(file, m_data->whose);
    rows.oneLibrary = m_data->oneLibrary.find(file, m_data->whose);
    rows.engine = m_data->engine.find(file, m_data->whose);
    if (m_data->engineUnwritable) {
        rows.engine = {};
        rows.engine.state = CatalogRows::State::Unwritable;
    }
    return rows;
}

namespace
{
// What every one of export.pdb's rows `ids` takes, each asked of `capacityOf`.
CommentLimit limitOf(const std::vector<std::int64_t> &ids,
                     const std::function<std::optional<infrastructure::rekordbox::PdbRowWriter::TrackCommentCapacity>(
                         std::int64_t)> &capacityOf)
{
    CommentLimit limit;
    for (const auto id : ids) {
        const auto capacity = capacityOf(id);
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
}  // namespace

CommentLimit StickPathIndex::limitFor(const TrackRows &rows) const
{
    if (!m_data || rows.rekordbox.state != CatalogRows::State::Listed) {
        return {};
    }
    return limitOf(rows.rekordbox.ids, [this](std::int64_t id) {
        const auto it = m_data->comments.find(id);
        return it == m_data->comments.end() ? std::nullopt : it->second;
    });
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

QString unreadableGenreNote(const QString &name, const TrackRows &rows)
{
    // The genres, not "its genre": over a damaged genres table a track that
    // names none is left alone too (#370).
    QStringList where;
    if (!rows.rekordbox.genresReadable) {
        where << QStringLiteral("export.pdb");
    }
    if (!rows.oneLibrary.genresReadable) {
        where << QStringLiteral("exportLibrary.db");
    }
    return name
        + QStringLiteral(" was left alone: Seabass can't read the genres in %1. "
                         "Set the genre in rekordbox and export the stick again.")
              .arg(where.join(QStringLiteral(" and ")));
}

QString unreadableGenreRefusal(const TrackRows &rows)
{
    QStringList where;
    if (!rows.rekordbox.genresReadable) {
        where << QStringLiteral("export.pdb");
    }
    if (!rows.oneLibrary.genresReadable) {
        where << QStringLiteral("exportLibrary.db");
    }
    return QStringLiteral("This genre can't be changed: Seabass can't read it in %1. "
                          "Set it in rekordbox and export the stick again.")
        .arg(where.join(QStringLiteral(" and ")));
}

bool genreTooLong(const std::string &genre)
{
    return QString::fromStdString(genre).size() > MaxGenreLength;
}

QString genreTooLongNote(const QString &name)
{
    return name + QStringLiteral(" was left alone: its new genre is longer than %1 characters, which Seabass does not write.")
                      .arg(MaxGenreLength);
}

QString trackFieldChangeId(TrackField field, const std::string &filePath)
{
    return QStringLiteral("addcue:track-") + fieldName(field) + QLatin1Char(':')
           + QString::fromStdString(editedFileKey(filePath));
}

TrackFieldEditChange::TrackFieldEditChange(QString pioneerRoot, QString enginePath, std::string filePath,
                                           std::string title, TrackFieldValue value, TrackRows rows)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)),
      m_filePath(std::move(filePath)),
      m_title(std::move(title)),
      m_value(std::move(value)),
      m_id(trackFieldChangeId(m_value.field, m_filePath)),
      m_rows(std::move(rows))
{
}

QString TrackFieldEditChange::id() const
{
    return m_id;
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
    if (m_value.field == TrackField::Genre) {
        return m_value.text.empty()
            ? QStringLiteral("Clear the genre of \"%1\"").arg(subject())
            : QStringLiteral("Set the genre of \"%1\" to \"%2\"").arg(subject(), QString::fromStdString(m_value.text));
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
    return {QStringLiteral("track-edit:") + QString::fromStdString(editedFileKey(m_filePath))};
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
    } else if (m_value.field == TrackField::Genre) {
        write.genre = m_value.text;
    } else {
        write.comment = m_value.text;
    }
    return {std::move(write)};
}

std::vector<std::string> TrackFieldEditChange::genresWritten() const
{
    return m_wroteGenre ? std::vector<std::string>{m_filePath} : std::vector<std::string>{};
}

namespace
{
struct TrackEditCount
{
    int edits = 0;
};
constexpr const char *CountKey = "track-edit:count";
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
// spelling (#425), or may mean another file now (#479): nothing to show the
// edit against, so it is only named.
bool lost(const CatalogRows &then, const CatalogRows &now)
{
    return now.state == CatalogRows::State::Ambiguous || now.state == CatalogRows::State::NotTold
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
        } else if (field == TrackField::Genre) {
            if (i >= then.genres.size() || j >= now.genres.size()) {
                continue;
            }
            // Exactly: another case is another genre written over.
            if (now.genres[j] != then.genres[i] && now.genres[j] != target.text) {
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

bool TrackFieldEditChange::listedOtherwise(const TrackRows &now)
{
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
            if (at.now.state == CatalogRows::State::NotTold) {
                m_listingNote = QStringLiteral("%1 was left alone: %2. %3")
                                    .arg(subject(), rowNotToldWhy({at.format}),
                                         rowNotToldAdvice(QStringLiteral("make the change again")));
                return true;
            }
            m_listingNote = (at.now.state == CatalogRows::State::Ambiguous
                                 ? QStringLiteral("%1 was left alone: %2 lists it under more than one spelling of its "
                                                  "path, so Seabass cannot tell which one is the track. Open Browse "
                                                  "Library again to see what it holds.")
                                 : QStringLiteral("%1 was left alone: %2 no longer lists it. Open Browse Library again "
                                                  "to see what it holds."))
                                .arg(subject(), formatLabel(at.format));
            return true;
        }
    }
    for (const Listing &at : listings) {
        if (listsOtherRows(at.then, at.now)) {
            m_sinceStaged = 1;
            m_listingNote = QStringLiteral("%1 was left alone: %2 lists it differently from when you chose its %3. %4")
                                .arg(subject(), formatLabel(at.format), fieldName(m_value.field), chooseAnewAdvice());
            return true;
        }
    }
    return false;
}

bool TrackFieldEditChange::commentHasNoRoom(const CommentLimit &limit)
{
    const QString why = commentNoLongerFits(m_value.text, limit);
    if (why.isEmpty()) {
        return false;
    }
    m_sinceStaged = 4;
    m_listingNote = subject() + QStringLiteral(" was left alone: its new comment can no longer be written. ") + why;
    return true;
}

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
    if (listedOtherwise(now)) {
        return;
    }
    const TrackField field = m_value.field;
    if (field == TrackField::Genre && genreTooLong(m_value.text)) {
        m_sinceStaged = 4;
        m_listingNote = genreTooLongNote(subject());
        return;
    }
    // Not known to be "no rating", so not taken for the value chosen
    // against, nor for a change that could be shown beside it. One that was
    // already there when the edit was made is what the user rated over.
    if (field == TrackField::Rating && !now.oneLibrary.ratingsReadable && m_rows.oneLibrary.ratingsReadable) {
        m_sinceStaged = 4;
        m_listingNote = unreadableRatingNote(subject());
        return;
    }
    // A genre a library names and Seabass cannot read, or a genres table it
    // cannot read (#370): left alone whenever it is so now, also when it was
    // so at staging. Written over, it would replace a genre nobody saw, and
    // over a damaged export.pdb table the write fails the save, and every
    // save after it.
    if (field == TrackField::Genre && (!now.rekordbox.genresReadable || !now.oneLibrary.genresReadable)) {
        m_sinceStaged = 4;
        m_listingNote = unreadableGenreNote(subject(), now);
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
        (void)commentHasNoRoom(found.index.limitFor(now));
    }
}

ChangeOutcome TrackFieldEditChange::apply(SaveContext &ctx)
{
    using State = CatalogRows::State;
    m_wroteRekordboxSide = false;
    m_wroteGenre = false;
    const bool genre = m_value.field == TrackField::Genre;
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
    const auto leftAlone = [&]() {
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
    };
    if (m_sinceStaged != 0) {
        return leftAlone();
    }
    QStringList written;
    std::set<std::string> besideNotTold;
    try {
        if (hasEngine1x(pioneer, engine)) {
            return ChangeOutcome::failure(
                QStringLiteral("The stick has an Engine 1.x library, which Seabass does not write, so \"%1\" was not "
                               "edited in any catalog: they would disagree.")
                    .arg(title));
        }
        // Where every library lists the file, looked up again before the
        // first of them is written: beforeSave() looked before any change of
        // this save wrote, and one applied since may have deleted the track
        // or given a library a row for its file (#425). The edit is then left
        // alone, with nothing of it written, and the rest of the save goes on.
        // A catalog that did not list the file when the edit was staged
        // is only looked at, read-only, to see that it still does not: it
        // is not opened for writing, backed up for this change, or put
        // through a write session (which would copy it back unchanged).
        TrackRows now;
        infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
        if (m_rows.oneLibrary.state == State::Listed) {
            if (!hasOneLibrary(pioneer)) {
                return ChangeOutcome::failure(
                    QStringLiteral("OneLibrary is no longer on the stick, so no catalog was written."));
            }
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            oneLibrary = &sharedOneLibraryWriter(ctx, pioneer);
            now.oneLibrary = oneLibraryRowsNow(ctx, pioneer, m_filePath, true);
        } else if (hasOneLibrary(pioneer)) {
            // The look before the save read it already (#424): that read is
            // the one used, unless a change of this save writes OneLibrary.
            now.oneLibrary = m_oneLibraryAsFound && !existingOneLibraryWriter(ctx, pioneer)
                ? *m_oneLibraryAsFound
                : oneLibraryRowsNow(ctx, pioneer, m_filePath, false);
        }
        FormatWriteSession *engineSession = nullptr;
        if (m_rows.engine.state == State::Listed) {
            if (!hasEngine(engine)) {
                return ChangeOutcome::failure(
                    QStringLiteral("Engine's library is no longer on the stick, so no catalog was written."));
            }
            engineSession = &sharedFormatWriteSession(ctx, "engine", engine, hint, Label);
            now.engine = engineRowsNow(ctx, engine, m_filePath, engineSession);
        } else if (hasEngine(engine)) {
            now.engine = engineRowsNow(ctx, engine, m_filePath, nullptr);
        }
        FormatWriteSession *pdbSession = nullptr;
        std::unique_ptr<infrastructure::rekordbox::PdbRowWriter> pdb;
        if (m_rows.rekordbox.state == State::Listed) {
            if (!hasPdb(pioneer)) {
                return ChangeOutcome::failure(
                    QStringLiteral("export.pdb is no longer on the stick, so no catalog was written."));
            }
            pdbSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, hint, Label);
            pdb = std::make_unique<infrastructure::rekordbox::PdbRowWriter>(exportPdbOf(pdbSession->writeRoot()));
            now.rekordbox = pdbRows(*pdb, pioneer, m_filePath, askWhoseRow(ctx).folders);
        } else if (hasPdb(pioneer)) {
            const FormatWriteSession *existing = existingFormatWriteSession(ctx, "rekordbox", pioneer);
            const infrastructure::rekordbox::PdbRowWriter found(exportPdbOf(existing ? existing->writeRoot() : pioneer));
            now.rekordbox = pdbRows(found, pioneer, m_filePath, askWhoseRow(ctx).folders);
        }
        if (listedOtherwise(now)) {
            return leftAlone();
        }
        besideNotTold = now.besideNotTold();
        if (pdb && m_value.field == TrackField::Comment
            && commentHasNoRoom(limitOf(now.rekordbox.ids, [&](std::int64_t id) {
                   return pdb->trackCommentCapacity(static_cast<uint32_t>(id));
               }))) {
            return leftAlone();
        }

        // OneLibrary first, then Engine, then export.pdb. Each is put back
        // by the save's rollback when a later one fails, so the order
        // decides only which failure is met first; export.pdb's write is
        // a whole-file replace onto the stick, the one most likely to meet
        // a stick that is full or gone, so it goes last and a failure
        // there has the most to roll back rather than the least.
        if (oneLibrary) {
            // By the catalog's own spelling: its rows, and only them.
            const std::string path = rekordboxJoin(pioneer)(now.oneLibrary.spelling);
            if (genre) {
                oneLibrary->writeGenreForPath(path, m_value.text);
            } else if (rating) {
                oneLibrary->writeAnnotationForPath(path, m_value.rating.value_or(0), std::nullopt);
            } else {
                oneLibrary->writeAnnotationForPath(path, std::nullopt, m_value.text);
            }
            written << QStringLiteral("OneLibrary");
        }
        if (engineSession) {
            infrastructure::engine::LibdjinteropEngineCueWriter writer(engineSession->writeRoot());
            for (const auto id : now.engine.ids) {
                if (genre) {
                    writer.writeGenre(std::to_string(id), m_value.text);
                } else if (rating) {
                    writer.writeRating(std::to_string(id), m_value.rating);
                } else {
                    writer.writeAnnotation(std::to_string(id), std::nullopt, m_value.text);
                }
            }
            engineSession->noteItemApplied();
            written << productName(domain::product_names::kEngineDj);
        }
        if (pdb) {
            for (const auto id : now.rekordbox.ids) {
                const auto row = static_cast<uint32_t>(id);
                if (genre) {
                    if (!pdb->setTrackGenre(row, m_value.text)) {
                        return ChangeOutcome::failure(
                            QStringLiteral("The genre of \"%1\" cannot be written into export.pdb: its row has gone.")
                                .arg(title));
                    }
                } else if (rating) {
                    // 0 is how export.pdb says "no stars": the byte has no
                    // other value for it.
                    pdb->setTrackRating(row, m_value.rating.value_or(0));
                } else {
                    std::string refusal;
                    if (!pdb->setTrackComment(row, m_value.text, &refusal)) {
                        return ChangeOutcome::failure(
                            QStringLiteral("The comment on \"%1\" cannot be written into export.pdb: %2.")
                                .arg(title, QString::fromStdString(refusal.empty() ? "its row has gone" : refusal)));
                    }
                }
            }
            if (!pdb->commit()) {
                return ChangeOutcome::failure(QString::fromStdString(pdb->notWrittenText()));
            }
            pdbSession->noteItemApplied();
            // The origin ledger records export.pdb's ratings and comments
            // (the rekordbox baseline is read from it), so only a value
            // that reached export.pdb is reported.
            m_wroteRekordboxSide = true;
            written << QStringLiteral("export.pdb");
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
        // listed it and does not now leaves the edit alone above: this
        // is only reached when the stick lost all of them at once.
        return ChangeOutcome::failure(
            QStringLiteral("No catalog on the stick lists \"%1\" any more, so nothing was written.").arg(title));
    }
    m_wroteGenre = genre;
    noteRowsNotTold(ctx, title, besideNotTold);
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
