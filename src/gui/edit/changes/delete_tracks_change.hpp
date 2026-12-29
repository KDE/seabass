// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Deletes tracks that are in no playlist (Library Health, "Tracks not in
// any playlist") the way Clean Up deletes a duplicate: each file's row
// comes out of every library on the stick that lists it, and the file
// goes on the stick's pending-deletions list (Seabass/orphaned), naming
// the backup that still holds the rows, for Free Up Space to
// remove. One change for the whole selection, so each database is read
// once. Every file is checked again first: one that is in a playlist in
// any library by then is left alone and counted as skipped.
//
// Browse stages the same for the tracks of a playlist it deletes ("Delete
// playlist and its tracks", forPlaylist()), behind that playlist's
// DeletePlaylistChange in the same save. The check at Save is what makes
// it safe there: with the playlist gone by its turn, a track goes only if
// no other playlist in any library holds it by then, and if the playlist
// could not be deleted its tracks are still listed and all stay. Browse
// gives each entry a row for every library the stick has, whether or not
// the library listed the file when it was asked: the check at Save then
// looks the file up in each of them as it is by then.
//
// At Save a library's rows for a file are the rows its reader would list
// for it: every row whose stored path, joined as that reader joins it,
// has the file's application::normalizedPathKey and is the file's by what
// the stick holds (paths::isRowOfFile()). However many spellings a library
// has of the file, all are the file: it stays when any of them is in a
// playlist, and goes from all of them otherwise. Where the stick cannot
// tell whose a row is, the track is left alone and the summary names it.
//
// Browse's "Delete from Stick..." is the exception (forTrack()): the user
// chose this one track and was told its playlists, so it is taken out of
// them too, the other entries keeping their order. A playlist it got into
// after that does not keep it, but is named in the summary; a library that
// no longer lists it has nothing to remove. All such tracks of a save go
// together, with the first of them: one read and one write of each library,
// each playlist written again once. One left alone is left alone by itself.
// A cancel keeps all of them or none.
class DeleteTracksChange : public PendingChange
{
public:
    struct Entry
    {
        std::string filePath;
        std::string title;
        std::string artist;
        std::vector<domain::Track> rows;  // every library's row for the file
        // The libraries whose row in `rows` only names the file: they had
        // no row for it when Browse asked (entriesOf). One of these still
        // without a row at Save has nothing to remove; a real row missing
        // by then fails the save.
        std::vector<std::string> standIns;
        // Paths of other files the stick held under this one's path key
        // when the plan was read (#473). Where one can no longer be told
        // from this file at Save (it was removed since), its rows could be
        // either's, so the track is left alone.
        std::vector<std::string> otherFiles;
    };

    DeleteTracksChange(QString pioneerRoot, QString enginePath, std::vector<Entry> entries);
    // The tracks of `playlist` (its full path as Browse shows it), for
    // Browse's editor ("addcue"), under an id of the playlist's own.
    static std::unique_ptr<DeleteTracksChange> forPlaylist(QString pioneerRoot, QString enginePath, std::string playlist,
                                                           std::vector<Entry> entries);

    // One track, in playlists or not, for Browse's editor ("addcue").
    // `playlistsNamed`: those the user was told it is taken out of, by
    // their full paths as the stick had them.
    static std::unique_ptr<DeleteTracksChange> forTrack(QString pioneerRoot, QString enginePath, Entry entry,
                                                        std::set<std::string> playlistsNamed);

    static QString idFor();
    static QString idForPlaylist(const std::string &playlist);
    // `ofTwo`: the stick has another file under this one's path key, which
    // can be deleted in the same save, so the id has the path as spelled.
    static QString idForTrack(const std::string &filePath, bool ofTwo = false);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    int unitsWritten() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    // A playlist's tracks are written after everything else in the save
    // (see PendingChange::appliesLast). Its own unit, on purpose: tied to
    // the playlist's delete, a cancel would let it land without the
    // changes between the two, and one of those may be the add that puts
    // a track into another playlist to keep it. A cancel stops it
    // instead, and Browse then drops it (PlaylistEditController): the
    // tracks stay on the stick, in no playlist.
    // One track (forTrack()) as well: the save's other edits of it still
    // find its rows, and its playlists are looked up as those edits left them.
    bool appliesLast() const override { return !m_playlist.empty() || m_playlistsNamed; }
    // forTrack() only: the playlists the stick has the track in as the save
    // starts, before the save's own edits, to say which were not named; and
    // the rows that could not be compared with it.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return m_playlistsNamed.has_value(); }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool doneByAnEarlierOne() const override { return m_doneWithOthers; }
    QStringList unitKeys() const override;
    // How many of `changes` are tracks deleted together (forTrack()).
    static int deletedTogetherIn(const std::vector<std::shared_ptr<PendingChange>> &changes);

private:
    // apply() for `together`, this one first.
    ChangeOutcome deleteTogether(SaveContext &ctx, const std::vector<DeleteTracksChange *> &together);
    ChangeOutcome outcome() const;
    void sayWhatWasNotExpected(SaveContext &ctx) const;
    // The rows that could not be compared with the `deleted` tracks, once.
    static void sayWhatWasUnread(SaveContext &ctx, const std::vector<const DeleteTracksChange *> &deleted);
    // The directory the stick's libraries are in.
    std::filesystem::path stickRootPath() const;
    bool has(const std::string &format) const;

    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<Entry> m_entries;
    // Set for a playlist's tracks (forPlaylist()); empty for Library
    // Health's tracks in no playlist.
    std::string m_playlist;
    // Set for one track (forTrack()).
    std::optional<std::set<std::string>> m_playlistsNamed;
    std::set<std::string> m_playlistsNotNamed;
    // The rows whose path could not be read, any of which may be the file.
    std::vector<domain::Track> m_unreadRows;
    int m_deleted = 0;
    // Nothing to delete: another change of this save did it.
    bool m_deletedBefore = false;
    // An earlier change of this save deleted this one's track with its own.
    bool m_doneWithOthers = false;
};

}  // namespace seabass::gui
