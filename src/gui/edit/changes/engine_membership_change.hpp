// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Sync after Rekordbox Export: one Engine playlist's entries brought in
// line with rekordbox's copy of it, one change per playlist (the
// proposal's MembershipEdits for that playlist), removes first, then adds
// in rekordbox's order. The adds' rows are looked up before anything is
// written: a remove that shares its item key or its file's key with an add
// left out (below) stays undone, so a move or a swap never loses its
// entry (#488).
//
// Tracks are found by their file at apply time, as the Engine reader
// lists them (the save's EngineTrackFileIndex, sharedEngineTrackFiles(),
// in its write root), never by an id from the scan, so an add staged
// after an AddEngineTrackChange of the same save finds the row that
// change made. Each lookup asks (askWhoseRow(), #488), with what every
// library of the save's stick shows of two tracks of almost one name
// learnt first (learnTwoTracks()): a row is taken only where the stick says
// it is the file's. An add asks with rekordbox's own file of the track
// (Add::rekordboxFilePath). An add or a remove whose file has no row but
// one the stick cannot tell is left alone, the others going on, with a
// summary note saying why (rowNotToldReason()) and its item key reported
// (itemKeysLeftAlone()); the change is left alone when nothing else was
// written. An anchor so left out is missing. The plan refuses such an add
// or remove before it gets here (EngineUpdateInput::twoTracksKeys).
//
// An add goes right after its anchor, the member before it in rekordbox's
// playlist that Engine holds (insertIntoEnginePlaylistById), or first when it
// has none (insertAtStartOfEnginePlaylistById; MembershipEdit's empty
// afterPathKey). It is appended when the anchor is missing at apply time:
// the anchor's file has no Engine row (its add was left unticked) or that
// row is not in the playlist. A track already in the playlist stays where
// it is and counts as already there. A remove takes the track's entries
// out (removeFromEnginePlaylistById); the row and its other playlists stay.
// Each insert and remove reads its list back as one chain in the order
// asked before it commits.
//
// Fails the change, the save loop putting m.db back, when: the playlist
// path does not name exactly one Engine playlist (none: its create was
// not staged before this; several: ambiguous), an added file or an anchor
// file has two Engine rows (Clean Up first), an added file has none, or a
// remove's id is not one of its file's rows. The two-row refusal cannot
// fire on a schema with UNIQUE(Track.path), 3.x's, since rows are found by
// the exact path; it stays for one without, and two spellings of one file
// are the planner's DuplicateEngineRows, which stages nothing. A remove
// whose file has no row any more, and none the stick cannot tell, is left
// out (gone since the scan). Nothing to do at all is a skip.
//
// Unit "playlists", verb "updated"; the description counts the entries.
// Writes the save's one Engine write session, m.db declared, Engine 1.x
// refused.
class EngineMembershipChange : public PendingChange
{
public:
    struct Add
    {
        // Absolute, on the stick as it is mounted now: the file of the
        // Engine row the plan paired with the track.
        std::string filePath;
        // The member to put it after, by its file; nullopt: first in the
        // playlist.
        std::optional<std::string> afterFilePath;
        std::string title;  // for the log
        // rekordbox's own file of the track, absolute, when known. Where it
        // spells the key of `filePath` otherwise (normalizedPathKey), the
        // row is looked up for this file, so the stick is asked whether
        // Engine's row is rekordbox's track's (#488). A pair matched by name
        // (#337) keeps `filePath`.
        std::string rekordboxFilePath;
        // The record's key of this entry (memberItemKey), when known: one
        // left alone is reported by it (itemKeysLeftAlone()).
        std::string itemKey;
    };
    struct Remove
    {
        std::string engineSourceId;
        // What the id was read with, to confirm it by at apply time.
        std::string filePath;
        std::string title;  // for the log
        std::string itemKey;  // as Add's
    };

    // playlistTitles, when given, must be Engine's own titles of the
    // playlist, as read from its m.db: a title from rekordbox can spell
    // the path differently, and then no Engine playlist has those titles
    // and every save is refused, rescan or not.
    EngineMembershipChange(QString enginePath, std::string playlistPath, std::vector<Add> adds,
                           std::vector<Remove> removes, int itemCountHint,
                           std::vector<std::string> playlistTitles = {});

    static QString idFor(const std::string &playlistPath);

    // For each remove, whether it is of the entry of an add left out
    // (`addLeftOut`), by their item key or their file's key (`keyOf`,
    // normalizedPathKey): it stays undone with the add, and that add is
    // marked in `addMoved`. With nothing left out `keyOf` is never asked,
    // and else once a remove and once an add left out.
    static std::vector<bool> removesOfLeftOutAdds(const std::vector<Add> &adds, const std::vector<bool> &addLeftOut,
                                                  const std::vector<Remove> &removes, std::vector<bool> &addMoved,
                                                  const std::function<std::string(const std::string &)> &keyOf);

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

    // What the last apply() did, entry by entry.
    int entriesAdded() const { return m_added; }
    int entriesRemoved() const { return m_removed; }
    // Adds already in the playlist and removes already out of it (or of
    // the library): nothing to write for them.
    int entriesAlreadyDone() const { return m_alreadyDone; }
    // Adds and removes left out because the stick cannot tell which file
    // their only Engine row means (#488); each with a summary note.
    int entriesLeftAlone() const { return m_leftAlone; }
    bool notesWhyLeftAlone() const override { return true; }
    // Their item keys, when the change wrote others and returned success.
    std::vector<std::string> itemKeysLeftAlone() const override { return m_itemKeysLeftAlone; }

private:
    QString m_enginePath;
    std::string m_playlist;
    std::vector<Add> m_adds;
    std::vector<Remove> m_removes;
    int m_itemCountHint = 1;
    // The playlist's titles from the top level down, when known (#324).
    std::vector<std::string> m_playlistTitles;
    int m_added = 0;
    int m_removed = 0;
    int m_alreadyDone = 0;
    int m_leftAlone = 0;
    std::vector<std::string> m_itemKeysLeftAlone;
};

}  // namespace seabass::gui
