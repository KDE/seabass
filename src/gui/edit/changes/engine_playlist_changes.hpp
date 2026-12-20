// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <memory>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Sync after Rekordbox Export: Engine's playlist tree brought in line with
// rekordbox's, one playlist per change, each through the save's Engine
// write session, m.db declared, Engine 1.x refused, a playlist named by
// its full path ("Folder/List", as the Engine reader spells it). Folders
// are playlists in Engine (a playlist with children), so the same changes
// make and rename both. Unit "playlists".
//
// Staged in the plan's order (creates parents first, then the track adds,
// renames parents first, memberships, ..., deletes deepest first), so a
// change finds what the ones before it made.

// Creates the playlist at `path` with every missing playlist above it
// (createEnginePlaylist), each last among its siblings. A path Engine
// already has exactly once is a skip (made since the scan, by the player
// or an earlier change); one it spells more than once fails the change.
// Afterwards the path must name exactly one playlist.
class CreateEnginePlaylistChange : public PendingChange
{
public:
    // `titles`: the titles `path` joins, top level first, when known. A
    // title may hold a "/", so the playlist is built from these, never by
    // cutting `path` (#327). Empty: `path` is one title, and one that
    // holds a "/" is refused, since it cannot be told which is meant (#324).
    CreateEnginePlaylistChange(QString enginePath, std::string path, int itemCountHint,
                               std::vector<std::string> titles = {});

    static QString idFor(const std::string &path);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_enginePath;
    std::string m_path;
    std::vector<std::string> m_titles;
    int m_itemCountHint = 1;
};

// Renames the playlist at `from` to `to` (renameEnginePlaylistById): a new
// title in place, or a move under the existing playlist `to`'s parent path
// names, last there. It keeps its id, its entries in their order and its
// children. Already done (no playlist at `from`, exactly one at `to`) is a
// skip; every other refusal of renameEnginePlaylistById fails the change.
// Afterwards `from` must name none and `to` exactly one.
class RenameEnginePlaylistChange : public PendingChange
{
public:
    // `toTitles`: the titles `to` joins, top level first, when known. A
    // title may hold a "/", so the new place is found from these, never by
    // cutting `to` (#324). Empty: as CreateEnginePlaylistChange's.
    // `engineId`: the Playlist.id `from` had when the stick was read; with
    // another playlist there by now, nothing is renamed. 0: not known.
    RenameEnginePlaylistChange(QString enginePath, std::string from, std::string to, int itemCountHint,
                               std::vector<std::string> toTitles = {}, std::int64_t engineId = 0);

    static QString idFor(const std::string &from);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_enginePath;
    std::string m_from;
    std::string m_to;
    std::vector<std::string> m_toTitles;
    int m_itemCountHint = 1;
    std::int64_t m_engineId = 0;
};

// Deletes the playlist at `path` from Engine only, with every playlist
// below it; the tracks stay. Browse's DeletePlaylistChange with no
// PIONEER root and the Engine library alone, wrapped in OwnedChange for
// this page. Its id is "rekordbox-export-sync:addcue:delete-playlist:"
// plus the path; it refuses a path Engine spells twice and skips one it
// no longer has. It carries the save's Engine item count and the page's
// backup label, like the page's other Engine changes: it can be the
// save's first Engine write (an old playlist of a reused id, staged
// before its successor's create), which opens the write session. It
// refuses (fails the save) while Engine still has anything below the path:
// the page stages what it takes out from below first, so whatever is left
// there no row of the save deletes or moves, and must not go with it (#137).
// `engineId`: the playlist's id in Engine as the stick was read; another
// one at the path by then is refused (#324). 0: by the path alone.
std::unique_ptr<PendingChange> deleteEnginePlaylistChange(QString enginePath, std::string path, int itemCountHint,
                                                          std::int64_t engineId = 0);

}  // namespace seabass::gui
