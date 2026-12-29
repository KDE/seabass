// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <optional>
#include <vector>

namespace seabass::gui
{

// One playlist edit as Browse asked for it, at PlaylistEditController's
// own level: the call that staged it, not the PendingChange it made.
// Kept so the call can be made again (see StagedEditsStore).
//
//   kind: "create", "create-where-missing", "delete", "deleteWithTracks",
//         "add", "add-where-missing", "remove", "move", "rename",
//         "move-playlist", "create-folder", "delete-folder",
//         "order-playlists" or "deleteTrack" (`file`, its `title`, and
//         as `titles` the playlists the user was told it leaves, joined by
//         U+001E; no playlist of its own)
//   playlist: the playlist as the page named it; for a rename, the path
//             the stick has; for "move-playlist", the moved node's titles
//             joined by PlaylistFileSeparator, and `title` the target
//             folder's the same way (empty: the top level), `newName` the
//             sibling it goes before (empty: last); for "create-folder",
//             the folder's name, and `title` the folder it goes into the
//             same way (empty, as in batches kept before it had one: the
//             top level); for "delete-folder", the folder's titles
//             joined by PlaylistFileSeparator, and `title` what it held
//             when the user agreed to delete it: its folderEntries()
//             joined by U+001E, so it is refused if that changed; for
//             "order-playlists" (#384), the folder's titles joined by
//             PlaylistFileSeparator (empty: the top level), `title` its
//             children's titles in the new order the same way, `newName`
//             the row dragged, and `shown` the library Browse showed;
//             dropped with a move into the folder (movePlaylistInOrder),
//             `anyway` is true and `titles` the moved playlist's titles,
//             so a replay keeps both or neither. An
//             older build refuses the kind it does not know, one edit,
//             and keeps the rest
//   file: the track's file, absolute in memory, relative to the stick's
//         mount point on disk
//   anyway: an add the user confirmed past "Not in every library"
//   toIndex: a place in the playlist; for "deleteWithTracks", the number
//            of tracks the user agreed to let go, and `titles` their
//            files relative to the stick, joined by U+001E, so it is
//            refused if another one would go (#652)
struct StagedEditRequest
{
    QString kind;
    QString playlist;
    QString file;
    QString title;
    int toIndex = -1;
    QString newName;
    bool anyway = false;
    // For an edit of a playlist's tracks: the playlist's titles, from the
    // top level down, joined by PlaylistFileSeparator; empty when not known.
    QString titles;
    // For the same: the library Browse showed as the edit was made
    // ("rekordbox", "onelibrary", "engine"), whose order Save writes in
    // every library. Empty, as in batches kept before it was: each keeps
    // its own order.
    QString shown;
    // For "remove": the playlist the track is moved to by an "add" kept
    // beside it, empty when it is only taken out. A batch kept before this
    // was does not say (moveKnown false): such a removal may be half of a
    // move.
    QString moveTo;
    bool moveKnown = true;

    bool operator==(const StagedEditRequest &) const = default;
};

struct StagedEdits
{
    QString libraryId;
    QString stickLabel;
    QString savedAtUtc;
    QString appVersion;
    // In the order they were staged.
    std::vector<StagedEditRequest> requests;
};

// Browse's staged playlist edits, kept on this machine while they are
// staged, so a crash does not take them along. Seabass crashed a minute
// after a save on 2026-10-17, and staged edits lived only in memory
// until Save: a batch someone spent half an hour on would have gone with
// it. Now the controller writes the whole batch here every time it
// changes, and Browse offers it back when the stick is opened again.
//
// A snapshot, not a log: one JSON file per library id, rewritten whole,
// removed when nothing is staged. Local, never on the stick: staging
// never writes the stick, which may be a browsed backup, read-only, or
// pulled. Next to the edit-lock cookies (appDataDirectory()), named
// after the library id (application::libraryFileStem). A file an older
// build kept under the name it used is taken over when it holds this
// library's id.
//
// File paths are kept relative to the stick's mount point and re-rooted
// on the mount point of the day when read: the same stick mounts
// somewhere else tomorrow.
class StagedEditsStore
{
public:
    // appDataDirectory()/"staged-edits".
    StagedEditsStore();
    // A test's own directory.
    explicit StagedEditsStore(QString directory);

    QString directory() const { return m_directory; }
    QString pathFor(const QString &libraryId) const;

    // Writes `edits` whole (atomically), its files made relative to
    // `mountPoint`; with no requests, removes the file instead. False when
    // the file could not be written, or one is there that cannot be read:
    // it is left as it is.
    bool write(const StagedEdits &edits, const QString &mountPoint) const;
    // The edits kept for `libraryId`, their files re-rooted on
    // `mountPoint`; nothing when there is no file, it holds no edit, or
    // it cannot be read.
    std::optional<StagedEdits> read(const QString &libraryId, const QString &mountPoint) const;
    void remove(const QString &libraryId) const;

    // `path` relative to `mountPoint` with '/' separators, or `path` as it
    // is when it does not lie below it.
    static QString relativeTo(const QString &mountPoint, const QString &path);
    // `relative` under `mountPoint`, spelled with the platform's
    // separators as the scan spells a track's file; an absolute path is
    // left as it is.
    static QString reroot(const QString &mountPoint, const QString &relative);

private:
    // The file an older build kept for `libraryId`, when there is one and
    // it holds that id; otherwise empty.
    QString legacyFileFor(const QString &libraryId) const;

    QString m_directory;
};

}  // namespace seabass::gui
