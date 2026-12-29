// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QHash>
#include <QString>
#include <QStringList>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::gui
{

// One row of the lists Browse makes of a library's tracks (#554): a folder
// ("Artists") or a view in it (an artist), which lists its tracks as a
// playlist does, but is written nowhere and cannot be changed.
struct TrackView
{
    // Never a playlist's path: starts with TrackViews::Mark. What a folder
    // holds has the folder's key, TrackViews::Below and more.
    QString key;
    QString name;
    int depth = 0;
    bool folder = false;
    // Can be shown together with others like it: the tracks in all of them
    // (TrackViews::with()). A My Tag is one, an artist is not.
    bool combines = false;
    // The tracks of a view, the views of a folder.
    int count = 0;
    // The row after the last one inside it.
    std::size_t end = 0;
    // What a filter looks in: the name without its case and accents.
    QString folded;
    // Why the list cannot be changed, and what order it is in, in words
    // ("sorted by ..."), as the folder it is in has them.
    QString readOnlyText;
    QString orderName;
    // The tracks of a view by sourceId, in the order they are listed.
    std::vector<std::string> tracks;

    bool operator==(const TrackView &) const = default;
};

// The rows of all of them, folders before what they hold, to any depth.
class TrackViews
{
public:
    static constexpr QChar Mark{0x01};
    static constexpr QChar Below{0x1f};
    // Between the keys of views shown together, which make one key.
    static constexpr QChar And{0x1e};

    // Built from the top: a folder takes what is added until closeFolder().
    // `id` is the row's own among its siblings, without a Below in it unless
    // what follows one only tells rows of one name apart (current()). The
    // texts are those of all the lists in it; empty: the folder's above it.
    void openFolder(const QString &id, const QString &name, const QString &readOnlyText = {},
                    const QString &orderName = {});
    void addView(const QString &id, const QString &name, std::vector<std::string> tracks, bool combines = false);
    void closeFolder();
    // `counted` in place of the number of views in the folder just closed.
    void closeFolder(int counted);

    const std::vector<TrackView> &all() const { return m_rows; }
    const TrackView *find(const QString &key) const;
    // `key`, or where it is gone the one row left that differs from it only
    // in what told rows of one name apart: an album's artist is known to one
    // library and not to another. Of several views, those that are left. Empty
    // for none.
    QString current(const QString &key) const;
    // The names of the My Tags of `key` that are gone.
    QStringList myTagsGone(const QString &key) const;
    // The keys that make up `key` where it is of several views, else itself.
    static QStringList partsOf(const QString &key);
    // What `key` lists: a view, or for several the tracks in all of them, in
    // the order each has them. None when one of them is not there, or cannot
    // be combined.
    std::optional<TrackView> shown(const QString &key) const;
    // The key of `shown` and `key` together, or of `shown` without `key` where
    // it is one of them ("" when nothing is left). `key` alone where the two
    // cannot be combined.
    QString with(const QString &shown, const QString &key) const;
    // The keys of the rows to list. With no filter: those not inside a folder
    // that `open` does not name. With one: every view whose name holds it, case
    // and accents aside, and the folders above those.
    QStringList listed(const QStringList &open, const QString &filter) const;

    bool operator==(const TrackViews &other) const { return m_rows == other.m_rows; }

private:
    QString keyFor(const QString &id) const;

    std::vector<TrackView> m_rows;
    std::vector<std::size_t> m_open;
    QHash<QString, std::size_t> m_byKey;
};

// "Artists", "Albums" and "My Tags" of a library; empty for one without
// tracks.
//
// Names that differ only in case, in how an accent is stored or in blanks
// around them are one, spelled as most tracks have it. Sorted without regard
// to case and accents ("Émilie" among the E); tracks that name none come last,
// as "No Artist" and "No Album". An artist tag is one name, however many
// artists it names.
//
// An album is one view however many artists are on it, and all songs of one
// album name are one album unless there is good evidence they are not: the
// album's artist differs, or neither a folder nor an artist ties them together
// and each part has enough songs to be an album (SongsToStandApart). A
// folder that holds songs of other albums too ties nothing together. In doubt
// they stay together: an album in pieces is harder to make sense of than two
// that share a row. Albums that share a name say whose they are.
//
// "My Tags" (#369) is there where the library carries rekordbox's tags and
// their list was read: a folder for each category and a view for each tag, in
// rekordbox's own order, those no track has among them.
//
// Takes no lock and touches nothing else: made on the thread that read them.
inline constexpr std::size_t SongsToStandApart = 3;
TrackViews makeTrackViews(const std::vector<domain::Track> &tracks);

// The keys of "My Tags" and of a tag in it. A tag's holds its and its
// category's id and name: another library of the stick may give the id to
// another tag, which is then not taken for this one.
QString myTagsKey();
QString myTagKey(const domain::MyTag &tag);

}  // namespace seabass::gui
