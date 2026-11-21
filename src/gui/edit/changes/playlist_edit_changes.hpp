// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::infrastructure::rekordbox
{
class PdbRowWriter;
}

namespace seabass::gui
{

// Where a playlist at `playlist` (its full path, "Folder/List") is on the
// stick, read now, each library opened once: libraries are "rekordbox",
// "onelibrary", "engine". Slow on a stick (each catalog is read whole), so
// Browse asks it off the GUI thread.
struct PlaylistWhereabouts
{
    // The libraries the stick has at all: where a new playlist goes.
    QStringList onStick;
    // The ones holding a playlist at that path: what an edit of it writes,
    // and backs up.
    QStringList having;
    // The ones where more than one playlist spells that path (two of one
    // name in a folder, or a name holding a "/"): editing by path would
    // have to guess there, so Browse refuses, and the changes fail rather
    // than guess if it happens by Save.
    QStringList several;
    // The ones where the node at that path is a folder (rekordbox,
    // OneLibrary), counted in `having` all the same. A folder is not the
    // playlist Browse lists by that name: it takes no tracks, and an add,
    // a rename or a delete of the playlist leaves that library alone.
    QStringList folders;
    // The ones where other playlists lie below the node at that path, also
    // counted in `having`. Engine has no folders of its own kind: a
    // playlist holding others is one, and keeps tracks of its own. A
    // delete of it would take the ones inside along, so Browse's delete
    // leaves that library alone; a rekordbox or OneLibrary folder holding
    // playlists is listed here too.
    QStringList holdingOthers;
    // Asked with a file: the libraries on the stick with a row for it,
    // looked up as AddToPlaylistChange looks it up (export.pdb by its path
    // on the stick, OneLibrary's content rows, Engine's tracks by the path
    // relative to the library). A library holding the playlist that is not
    // here would be left alone by an add, so Browse asks first.
    QStringList withFile;
};
PlaylistWhereabouts playlistWhereabouts(const QString &pioneerRoot, const QString &enginePath, const std::string &playlist,
                                        const std::string &filePath = {});

// Every playlist one library holds, by full path ("Folder/List"), folders
// left out, read now: catalog is "rekordbox" or "onelibrary" with the
// PIONEER folder, or "engine" with the Engine Library folder. What the
// tracks' memberships cannot say: an empty playlist holds none. Nothing
// when the library is missing or cannot be read.
struct PlaylistPathsRead
{
    std::vector<std::string> paths;
    // Every node, folders included (Engine counts any playlist with
    // children as a folder, and the Rename dialog wants its title too),
    // as its spelled path and its titles from the top level down. A title
    // may hold a "/", so the path cannot be cut back into them (#327,
    // #328). A stopgap for #324's playlist path type.
    struct Node
    {
        std::string path;
        std::vector<std::string> titles;
    };
    std::vector<Node> nodes;
};
PlaylistPathsRead playlistPathsIn(const std::string &catalog, const std::string &path);

class SaveContext;

// Creates an empty playlist at `playlist` ("Folder/List") in each library
// named ("rekordbox", "onelibrary", "engine") that has none at that path
// by now, during a save, each through its own writer (#62's reference
// export for the two rekordbox ones), last in its level. A path with a
// folder goes into that folder, which export.pdb and OneLibrary must
// already have. Engine builds the folders it lacks only from `titles`:
// the playlist's titles from the top level down, as the library it is
// followed from has them, used when they spell `playlist` (a title may
// hold a "/", #327; a stopgap for #324). Without them Engine, too, needs
// the folder. Returns the libraries it was created in;
// throws when one cannot be written or holds the path more than once.
// CreatePlaylistChange and AlignPlaylistChange (a playlist only some
// libraries have, followed from one that has it) both create through it.
QStringList createPlaylistIn(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                             const std::string &playlist, const QStringList &libraries, int itemCountHint,
                             const char *label, const std::vector<std::string> &titles = {});

// Creates an empty playlist at the top level, last there, in every
// library on the stick named, each through its own writer (#62's
// reference export for the two rekordbox ones). A library that has a
// playlist of that name by Save is left alone (made since, by the player
// or rekordbox); nothing created anywhere is a skip.
class CreatePlaylistChange : public PendingChange
{
public:
    CreatePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries);

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    QStringList m_libraries;
};

// Deletes a playlist from every library on the stick named, each through
// its own writer, the way rekordbox does it (#62). Tracks stay. A library
// where the node at that path is a folder (rekordbox, OneLibrary), or one
// holding other playlists (an Engine playlist with others inside), is left
// alone: a delete there would take everything below it along. The log
// says so; nothing deleted anywhere is a skip. Staged from Browse, whose editor
// is "addcue", and from Library Health's Playlists check, whose session
// belongs to "library-health": a session refuses a change of another
// owner than the batch's, so the stager says whose it is. A page that
// stages it among many changes of its own (Sync after Rekordbox Export)
// gives the save's item count and its own backup label: the first change
// of a save to write a library decides how its write session works and
// under which label its backups are filed.
class DeletePlaylistChange : public PendingChange
{
public:
    DeletePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries,
                         QString owner = QStringLiteral("addcue"), int itemCountHint = 1,
                         std::string label = "playlist-delete");

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    // Engine's playlist is deleted with the ones below it, as Engine's
    // delete takes them: Sync after Rekordbox Export's delete of a folder
    // rekordbox deleted, whose playlists it deletes first.
    void takeAlongWhatIsBelow() { m_takeAlongWhatIsBelow = true; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    QStringList m_libraries;
    QString m_owner;
    bool m_takeAlongWhatIsBelow = false;
    int m_itemCountHint = 1;
    std::string m_label;
};

// Puts one file at the end of a playlist in every library on the stick
// named, by path: an export.pdb entry appended as rekordbox does, a
// OneLibrary row after the last, an Engine entry linked last. A library
// whose playlist already holds the file, or that has no row for the file
// (an Engine-only track has no export.pdb row), is left alone and the log
// says so, as is an export.pdb or OneLibrary whose node at that path is a
// folder (an entry against it is a row no player reads); nothing added
// anywhere is a skip. The playlist may be one a
// CreatePlaylistChange staged before it makes in the same save. Given a
// place, each library that took the entry then has it moved there the way
// MoveInPlaylistChange writes a move: one change for a track dropped
// between two rows, not an add and a move.
class AddToPlaylistChange : public PendingChange
{
public:
    // toIndex: the place the entry takes in the playlist after the add,
    // from 0, clamped to the end; none, at the end. Same id either way, so
    // a placed add and a plain one for the same file replace each other.
    AddToPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath, QString title,
                        QStringList libraries, std::optional<int> toIndex = std::nullopt);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    std::optional<int> toIndex() const { return m_toIndex; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    QStringList m_libraries;
    std::optional<int> m_toIndex;
};

// Takes one file out of a playlist in every library on the stick that has
// both, by path: export.pdb's entries rewritten as rekordbox does, the
// OneLibrary rows renumbered, the Engine entry unlinked. A library whose
// playlist does not hold the file is left alone.
class RemoveFromPlaylistChange : public PendingChange
{
public:
    RemoveFromPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath,
                             QString title, QStringList libraries);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    QStringList m_libraries;
};

// Moves one file within a playlist to `toIndex` (from 0, its place in
// the playlist after the move, as Browse shows it) in every library on the
// stick named, each the way its own software writes an order: export.pdb's
// entries rewritten from entry_index 1 as rekordbox does, the OneLibrary
// rows numbered from 1 again, the Engine entry relinked in its chain. An
// index past the end of a library's copy puts the file last there. A
// library whose playlist does not hold the file, or holds it more than
// once (which copy moves would be a guess), is left alone and the log says
// why; nothing moved anywhere is a skip.
class MoveInPlaylistChange : public PendingChange
{
public:
    MoveInPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath,
                         QString title, int toIndex, QStringList libraries);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    int toIndex() const { return m_toIndex; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    int m_toIndex = 0;
    QStringList m_libraries;
};

// The one playlist export.pdb has at `path` ("Folder/List"), which is not
// a folder; nothing when it has none, or a folder, there. Throws when
// several rows spell the path.
std::optional<std::uint32_t> pdbPlaylistAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path);
// How many of export.pdb's playlists and folders spell `path`: more than
// one means an edit would have to guess which.
std::size_t pdbPlaylistCountAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path);

// Renames a playlist (the last segment of its path; the folders above it
// stay, and an Engine playlist's children follow it) in every library on
// the stick named, each through its own writer: export.pdb's level
// rewritten as rekordbox writes a level, OneLibrary's playlist row
// renamed, Engine's title. A library with no playlist at the old path,
// two there, or one at the new path already, is left alone and the log
// says why, and so is an Engine library with smart playlists filed by the
// old path, and a rekordbox or OneLibrary library where the node at the
// old path is a folder; nothing renamed anywhere is a skip. A name that is empty
// (trimmed), or holds "/" or ";", fails.
class RenamePlaylistChange : public PendingChange
{
public:
    RenamePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string newName,
                         QStringList libraries);

    static QString idFor(const std::string &playlist);
    // `playlist` with its last segment replaced by `newName`.
    static std::string renamedPath(const std::string &playlist, const std::string &newName);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    // The playlist by the path it has before the save: one playlist edit.
    QString playlistEdited() const override;
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_newName;
    QStringList m_libraries;
};

}  // namespace seabass::gui
