// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/track.hpp"

// Update Backup Stick (#348): what the main stick A has otherwise than its
// backup B, and who changed it. Two sticks alone cannot say that: "a cue was
// removed on A" and "a cue was added on B at a gig" look the same. So B holds
// a note of what both had in common last time (SticksInCommon), and every
// item is decided against it. Where the note says nothing, nobody is named
// and the DJ is asked. Pure: what is read, and what is written, is the
// caller's.
namespace seabass::domain
{

// One library's row of a track, as its stick has it.
struct ComparedRow
{
    std::string place;  // stickPlaceKey()
    std::optional<int> rating;
    std::string comment;
    std::string genre;
    bool genreUnread = false;  // Track::genreUnread: `genre` says nothing
    std::string title;
    std::string artist;
    std::string album;
    std::string key;
    bool namesUnread = false;  // Track::namesUnread: the last three say nothing
    std::vector<CuePoint> cues;
    // The cues are not known: damaged, or placed at a guessed rate.
    bool cuesUnread = false;
    // A digest that tells one beat grid, or one set of waveforms, from
    // another; empty when the track has none. Unset: not looked at, and then
    // nothing is said about it.
    std::optional<std::string> grid;
    std::optional<std::string> waveforms;
    // They are there and could not be read: that is said.
    bool gridUnread = false;
    bool waveformsUnread = false;
};

struct ComparedPlaylist
{
    std::vector<std::string> titles;  // of the folders above and its own, top level first
    bool folder = false;
    std::vector<std::string> members;  // places, in order
    // A track in it could not be read, or its place not told.
    bool membersUnread = false;
    // It has streaming tracks too: no files, so they are not in `members`.
    bool someStreaming = false;
};

struct ComparedLibrary
{
    // It is there and could not be read: not the same as a stick without it.
    bool unreadable = false;
    std::vector<ComparedRow> rows;
    std::vector<ComparedPlaylist> playlists;
    // The rows were read and the playlists not.
    bool playlistsUnread = false;
    // A row whose path could not be read: a track missing here may be it.
    bool someRowsUnplaced = false;
};

// By format: "rekordbox", "onelibrary", "engine". A library the stick does
// not have is not in it.
using ComparedStick = std::map<std::string, ComparedLibrary>;

// Which track is which (matchTracksAcrossSticks()), by place. A track in
// neither list is only on its own stick.
struct TrackPairing
{
    struct Pair
    {
        std::string placeOnA;
        std::string placeOnB;
    };
    std::vector<Pair> same;
    // Tracks that could not be paired for certain: nothing is said of them.
    // One that is in `same` too is paired: it is what another was unsure of.
    std::set<std::string> leftOutOnA;
    std::set<std::string> leftOutOnB;
    // Places whose file a Mac cannot open or tell from another's (#477), and
    // others in doubt. The track there and the one it is paired with are told
    // (FileInDoubt) and not compared: `same` may have the wrong one of the two.
    std::set<std::string> inDoubtOnA;
    std::set<std::string> inDoubtOnB;
    // The size of the file at each place, as measured on the stick, never as
    // a library says it: the two can differ with no file changed. None where
    // it is not known, or the place is in doubt.
    std::map<std::string, std::uint64_t> sizesOnA;
    std::map<std::string, std::uint64_t> sizesOnB;
};

// What both sticks had alike after the last update, item by item. Only what
// was read as equal on both is ever put in: an item left as it was keeps its
// older entry, or has none. An item both had empty has none either, as it
// says nothing a missing entry doesn't.
struct SticksInCommon
{
    struct Row
    {
        std::optional<int> rating;
        std::string comment;
        std::string genre;
        std::vector<CuePoint> cues;
        std::string grid;
        std::string waveforms;
    };
    struct Track
    {
        std::string placeOnA;
        // Of the file on each stick, 0 where not known. With both otherwise
        // now, the places hold another file and the entry says nothing of it.
        std::uint64_t sizeOnA = 0;
        std::uint64_t sizeOnB = 0;
        std::map<std::string, Row> rows;  // by format; there: both had the track in it
    };
    struct Member
    {
        std::string placeOnB;
        bool placed = false;  // its place among the other placed ones is known too
        bool operator==(const Member &) const = default;
    };
    struct Playlist
    {
        bool folder = false;
        std::vector<Member> members;
    };
    std::map<std::string, Track> tracks;  // by place on B
    std::map<std::string, std::map<std::vector<std::string>, Playlist>> playlists;  // by format and titles
    // What the DJ did not want, by StickDifference::key, with what A had
    // then: it is offered unticked until A has something else.
    std::map<std::string, std::string> declined;
};

struct StickDifference
{
    enum class Kind {
        Track,  // in this library or not
        Rating,
        Comment,
        Genre,
        HotCue,
        MemoryCue,
        Grid,
        Waveforms,
        Playlist,  // there or not, with all it holds
        Member,    // one track in a playlist both have
        Order,
        PlaylistRenamed,  // the same tracks under another name or folder
    };
    enum class Verdict {
        TakeFromA,    // A changed it, or B lacks it
        RemovedOnA,   // gone from A, on B as it was with all below it: never ticked by itself
        BackupsOwn,   // B's own, left alone
        Ask,          // both changed it, or nothing says who did
    };

    Kind kind = Kind::Track;
    Verdict verdict = Verdict::Ask;
    std::string format;
    // Of Ask: the note has it, and both have it otherwise. Else nobody knows.
    // Never set for a whole track or playlist gone from A: that B's is not
    // as noted may only mean that the note never had all of it.
    bool bothChanged = false;
    // The DJ said no to just this the last time.
    bool declinedBefore = false;
    // A's side was not read or looked at in full, or it is a playlist with a track nothing
    // is said about: whoever writes it to B must not take what is missing for
    // empty. StickComparison::notCompared has what could not be read.
    bool partlyReadOnA = false;

    std::string placeOnA;  // of the track; empty where a stick lacks it
    std::string placeOnB;
    std::vector<std::string> titles;     // of the playlist, on A if it is there
    std::vector<std::string> titlesOnB;  // PlaylistRenamed: its name on B
    // The cue on each stick, of HotCue and MemoryCue.
    std::optional<CuePoint> cueOnA;
    std::optional<CuePoint> cueOnB;

    // The same item gets the same key in the next comparison.
    std::string key;
    // A's side of it, to tell whether A still has what was declined.
    std::string stateOnA;

    bool ticked() const { return verdict == Verdict::TakeFromA && !declinedBefore; }
};

// What the two have otherwise and no update can bring in line yet. It is
// told so that nobody takes the two for alike, and is in no note.
struct ToldOnly
{
    enum class What { Title, Artist, Album, Key };
    What what = What::Title;
    std::string format;
    std::string placeOnA;
    std::string placeOnB;
    std::string onA;
    std::string onB;
};

// What nothing can be said about. Never shown as a change.
struct NotCompared
{
    enum class Reason {
        LibraryUnreadable,  // on one of the sticks
        LibraryOnlyOnA,     // B has no such library
        LibraryOnlyOnB,
        TwoRows,            // the library has two entries for the file
        FileInDoubt,        // TrackPairing::inDoubtOnA and B
        TrackNotTold,       // may be one whose path could not be read
        CuesUnread,
        GenreUnread,
        GridUnread,
        WaveformsUnread,
        TwoCuesOnAPad,
        CuesApart,          // by no more than a decoder may shift them, and the note has none:
                            // nobody knows whether a cue was moved
        PlaylistsUnread,    // the rows were read
        TwoPlaylists,       // of one name in one folder
        FolderAndPlaylist,  // a folder on one stick, a playlist on the other
        MembersUnread,
        RowsUnplaced,     // tracks whose path cannot be read, or is off the stick: how many
                          // and which is not known, so once a library
        NamesUnread,      // the artist, album or key
        StreamingTracks,  // in this playlist; the rest of it is compared
    };
    Reason reason = Reason::LibraryUnreadable;
    std::string format;
    std::string placeOnA;
    std::string placeOnB;
    std::vector<std::string> titles;
};

struct StickComparison
{
    std::vector<StickDifference> differences;
    std::vector<ToldOnly> toldOnly;
    std::vector<NotCompared> notCompared;
    // The next note: `note` with everything the two sticks now have alike.
    // After a save it is taken from a comparison of what was read back.
    SticksInCommon inCommon;
};

// `note` nullptr: B has none that counts. `declinedNow`: the keys of the
// differences the DJ just said no to, for the next note.
//
// The order of siblings in the playlist tree is not compared.
StickComparison compareSticks(const ComparedStick &a, const ComparedStick &b, const TrackPairing &pairing,
                              const SticksInCommon *note, const std::set<std::string> &declinedNow = {});

}  // namespace seabass::domain
