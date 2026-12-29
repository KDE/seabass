// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QHash>
#include <QString>
#include <QStringList>

#include <cstddef>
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
    // The tracks of a view, the views of a folder.
    int count = 0;
    // The row after the last one inside it.
    std::size_t end = 0;
    // What a filter looks in: the name as application::foldedText() has it.
    QString folded;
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

    // Built from the top: a folder takes what is added until closeFolder().
    // `id` is the row's own among its siblings.
    void openFolder(const QString &id, const QString &name);
    void addView(const QString &id, const QString &name, std::vector<std::string> tracks);
    void closeFolder();
    // `counted` in place of the number of views in the folder just closed.
    void closeFolder(int counted);

    const std::vector<TrackView> &all() const { return m_rows; }
    const TrackView *find(const QString &key) const;
    // The keys of the rows to list. With no filter: those not inside a folder
    // that `open` does not name. With one: every view whose name holds it, case
    // aside, and the folders above those.
    QStringList listed(const QStringList &open, const QString &filter) const;

    bool operator==(const TrackViews &other) const { return m_rows == other.m_rows; }

private:
    QString keyFor(const QString &id) const;

    std::vector<TrackView> m_rows;
    std::vector<std::size_t> m_open;
    QHash<QString, std::size_t> m_byKey;
};

// "Artists" and "Albums" of a library; empty for one without tracks.
//
// Names that differ only in case, in how an accent is stored or in blanks
// around them are one, spelled as most tracks have it. Sorted without regard
// to case and accents ("Émilie" among the E); tracks that name none come last,
// as "No Artist" and "No Album". An artist tag is one name, however many
// artists it names.
//
// An album is one view however many artists are on it. Albums of one name are
// told apart by the album's artist. Tracks without one go by their folder,
// except where the folders are only the artists' (Contents/<artist>/<album>,
// as rekordbox lays a stick out): there the album is a compilation, and one,
// when the artists have fewer than two tracks each on it, and otherwise an
// album of each artist. Albums that share a name say whose they are.
//
// Takes no lock and touches nothing else: made on the thread that read them.
TrackViews makeTrackViews(const std::vector<domain::Track> &tracks);

}  // namespace seabass::gui
