// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// One authored field of a track, as Browse's track details edit it (#105).
// Rating, comment and genre (#370). Another field (title, artist) is one
// more value here, its words in fieldName()/describe, and its write per
// catalog in TrackFieldEditChange::apply(), next to these two: the
// staging, the lookup of the track's rows in each catalog, the backups,
// the rollback and Undo are the same for every field.
enum class TrackField
{
    Rating,
    Comment,
    Genre,
};

struct TrackFieldValue
{
    TrackField field = TrackField::Rating;
    // Rating: 1 to 5 stars, or nullopt for none.
    std::optional<int> rating;
    // Comment and genre: the text, UTF-8, empty for none.
    std::string text;
};

struct CommentLimit;

// Every catalog on one stick read once (export.pdb whole, OneLibrary's
// content paths, Engine's track paths), each row's path folded to its
// key: a track shown is then answered from memory, without touching the
// stick again. Built off the GUI thread (buildStickPathIndex); copied
// cheaply, the rows are shared.
class StickPathIndex
{
public:
    QString pioneerRoot;
    QString enginePath;
    bool valid() const { return m_data != nullptr; }
    TrackRows rowsFor(const std::string &filePath) const;
    CommentLimit limitFor(const TrackRows &rows) const;
    // Every genre a library on the stick names and Seabass can read, each
    // spelling once as it is stored, sorted without regard to case (#370).
    const std::vector<std::string> &genreNames() const;

    struct Data;

private:
    friend StickPathIndex buildStickPathIndex(const QString &, const QString &);
    std::shared_ptr<const Data> m_data;
};

// A catalog of the stick that could not be read: `catalog` names it the
// way the pane says it ("export.pdb", "OneLibrary database", "Engine
// library"), what() is the technical detail, for the log.
class StickReadError : public std::runtime_error
{
public:
    StickReadError(std::string catalog, const std::string &detail)
        : std::runtime_error(detail), m_catalog(std::move(catalog))
    {
    }
    const std::string &catalog() const { return m_catalog; }

private:
    std::string m_catalog;
};

// Reads the stick: off the GUI thread. Throws StickReadError when a
// catalog that is there cannot be read. A WAL-mode database is read from
// a copy, so the stick is left byte for byte as it was. An Engine 1.x library is looked for at
// `enginePath` and, since the stick scan reports none for it, beside the
// PIONEER folder.
StickPathIndex buildStickPathIndex(const QString &pioneerRoot, const QString &enginePath);

// The same for one file, reading the stick (buildStickPathIndex).
TrackRows findTrackRows(const QString &pioneerRoot, const QString &enginePath, const std::string &filePath);

// What a user is told of the track `name` when OneLibrary holds a rating
// for it that Seabass cannot read: it is not known what an edit would
// replace, so the edit is left alone (#425).
QString unreadableRatingNote(const QString &name);
// The same for a genre a library names and holds no name for (#370).
QString unreadableGenreNote(const QString &name, const TrackRows &rows);
// Why a genre edit of a track whose genre Seabass cannot read is refused,
// and what to do: which library, as `rows` say (#370).
QString unreadableGenreRefusal(const TrackRows &rows);

// The longest genre Seabass writes, in UTF-16 code units (#370). A cap,
// rather than the room a genres row has on an export.pdb page: rekordbox's
// own tag fields stop at 255, and 255 code units (at most 510 bytes in
// export.pdb's UTF-16) fit any page. A genre longer than that, found by
// the export.pdb writer, would fail the save after OneLibrary and Engine,
// and every save after it.
inline constexpr int MaxGenreLength = 255;
bool genreTooLong(const std::string &genre);
// Why `name`'s staged genre is not written: too long (genreTooLong).
QString genreTooLongNote(const QString &name);

// The change's id for `field` of the file at `filePath`: one per field and
// track, so staging the same field again replaces the earlier value.
QString trackFieldChangeId(TrackField field, const std::string &filePath);

// The value of one field written into every catalog on the stick that
// holds the track, so the three stay level: export.pdb (its rating byte,
// its comment string in place, PdbRowWriter), OneLibrary (content.rating
// and content.djComment, OneLibraryCueWriter) and Engine (Track.rating
// and Track.comment through libdjinterop). The track is found in each by
// its file, the way the moved-file relink finds it (rekordboxLookupSpellings
// for export.pdb, the writers' own lookups for the others). After a
// re-export that renumbered the rows the edit is left alone: the values in
// the new rows were not the ones shown (#425). A catalog that does
// not list the file is left alone; one that lists it and cannot take the
// value fails the change, and the save puts back everything it wrote.
class TrackFieldEditChange : public PendingChange
{
public:
    // `rows` is where each catalog listed the file when the edit was
    // staged (findTrackRows()): at Save each must list it the same way,
    // or the edit is left alone and the save says which one does not
    // (#425), rather than writing the others and leaving the catalogs
    // disagreeing.
    TrackFieldEditChange(QString pioneerRoot, QString enginePath, std::string filePath, std::string title,
                         TrackFieldValue value, TrackRows rows);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList unitKeys() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    std::vector<RekordboxWrite> rekordboxWrites() const override;
    // The file, once the last apply() wrote its genre (#370): the save
    // reads the genres back for the record, so the next Sync asks nothing.
    std::vector<std::string> genresWritten() const override;
    // Counts the save's track edits, so the first one opens each
    // catalog's write session knowing how many writes are coming (one
    // whole-file replace of export.pdb for a large batch, not one each).
    // And reads the stick once for the whole save, before any change
    // writes, to see whether the edited field still holds in each catalog
    // what it held when the edit was staged (#424): a rating or comment
    // set on the player since is not written over.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    // Every leaveAlone() of apply() says why.
    bool notesWhyLeftAlone() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

    const TrackFieldValue &value() const { return m_value; }
    const std::string &filePath() const { return m_filePath; }

private:
    // Whether a library lists the file other than when the edit was staged
    // (#425): sets m_sinceStaged and m_listingNote. A library gone from the
    // stick, or one Seabass does not write, is apply()'s to refuse. Asked
    // before the save writes, and again in apply() before the first write: a
    // change earlier in the same save may have deleted the track, or given a
    // library a row for its file.
    bool listedOtherwise(const TrackRows &now);
    // Whether the comment can no longer be written under `limit`: sets the
    // same two. Asked at the same two times: another comment of this save
    // may have taken the room.
    bool commentHasNoRoom(const CommentLimit &limit);

    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_filePath;
    std::string m_title;
    TrackFieldValue m_value;
    // Made once: a session asks each change for it again and again, and
    // the key of a path is slow to make.
    QString m_id;
    TrackRows m_rows;
    // The last apply() wrote the rating into export.pdb or OneLibrary.
    bool m_wroteRekordboxSide = false;
    // The last apply() wrote the genre into a library.
    bool m_wroteGenre = false;
    // What beforeSave() found (#424): 0 nothing in the way, 1 the field
    // changed on the stick since staging, 2 it could not be read again, 3 a
    // library no longer lists the file, or not by one spelling (#425), 4
    // the field cannot be written over what the stick has: m_listingNote
    // says why.
    int m_sinceStaged = 0;
    // What the summary says when a library lists the file differently, or
    // for 4 above.
    QString m_listingNote;
    // OneLibrary's rows for the file as beforeSave() read them, when it
    // could: apply() checks an unlisted file against them rather than
    // decrypting the database a second time for the same save, as long as no
    // change of the save has written OneLibrary.
    std::optional<CatalogRows> m_oneLibraryAsFound;
};

// The longest comment every catalog holding the file can take (#105).
// OneLibrary's djComment and Engine's Track.comment are SQLite TEXT
// columns with no length of their own, so the limit comes from export.pdb
// alone: what its track row can take wherever it can be moved to (#108),
// in UTF-16 code units (PdbRowWriter::trackCommentCapacity()). No limit
// when export.pdb is absent or does not list the file.
struct CommentLimit
{
    bool limited = false;
    // How many units fit, when limited.
    std::size_t units = 0;
    // The field takes plain ASCII only (units are then characters too).
    bool asciiOnly = false;
    // export.pdb's row is one Seabass does not rewrite: no comment can be
    // written, whatever its length (units is 0).
    bool unwritable = false;
    // Why there is a limit, one plain sentence for a tooltip; empty when
    // there is none.
    std::string reason;
};

// From the rows findTrackRows() found: export.pdb's rows for the file
// decide it. Reads export.pdb whole: off the GUI thread.
CommentLimit commentLimitFor(const QString &pioneerRoot, const TrackRows &rows);

// One track's rows and comment limit, read together off the GUI thread
// for the track details; `error` says why they could not be read.
struct TrackLookup
{
    std::string filePath;
    TrackRows rows;
    CommentLimit limit;
    std::string error;
};
TrackLookup lookUpTrack(const QString &pioneerRoot, const QString &enginePath, const std::string &filePath);

// The plain sentence saying why `limit` holds, empty when it is none.
std::string limitReason(const CommentLimit &limit);

// Why `comment` cannot be written under `limit`, or empty when it can.
std::string commentLimitRefusal(const std::string &comment, const CommentLimit &limit);

// The same for a comment that could be written when it was typed and no
// longer can (#425), with what to do: whole sentences, for the message
// every user gets. Also for no comment on a row that takes none at all.
QString commentNoLongerFits(const std::string &comment, const CommentLimit &limit);

}  // namespace seabass::gui
