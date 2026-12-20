// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"

// Where the DJ first put each cue point of a track, before any path of
// Seabass's moved it (#192): Align Cue Points, Sync Cue Points' few-ms fix,
// Analyse again, Restore original analysis. A move writes the record before
// it writes the cues, in the same save, so a cue's placement is never lost
// to a second save that Undo Last Save no longer reaches.
//
// One record per audio file on the stick, its cues each of one library:
//
// - "rekordbox": DeviceLibrary's analysis files (export.pdb's rows), with
//   the OneLibrary rows naming the same files, whose cue tables mirror them;
// - "onelibrary": a OneLibrary row with analysis files of its own;
// - "engine": Engine's m.db, positions as Engine stores them (its own
//   timeline, no lead-in taken off).
//
// Positions are compared within CueOriginWithinMs: rekordbox keeps whole
// milliseconds, Engine samples, OneLibrary's cue table microseconds.
namespace seabass::domain
{

inline constexpr double CueOriginWithinMs = 1.0;

// Black is how a cue without a colour reads.
inline bool hasColour(const std::string &colour)
{
    return !colour.empty() && colour != "#000000";
}

// The decisions #192 leaves to Sebastian, each in one place so it is easy
// to turn (see the design note):
//
// - A restore puts back the colour and the name the record holds where
//   Seabass lost them (a build before #239 dropped a rekordbox cue's name
//   when it encoded the cue afresh). The DJ's own since then stay (#261).
inline constexpr bool CueOriginRestoresColourAndName = true;

// Whether a move may start a line. A move onto a place Seabass knows from
// elsewhere (Restore original analysis puts cues back where Analyse again
// found them) only continues lines: a line it started would call Analyse
// again's place the DJ's.
enum class CueOriginLines { StartNew, ContinueOnly };

// One cue's first place and where Seabass last put it.
struct CueOrigin
{
    std::string library;
    // The cue as it was before Seabass first moved it: kind, pad, start,
    // loop flag and loop end, colour and name.
    CuePoint origin;
    // Where Seabass last wrote it (a loop's end in lastEndMs, 0 otherwise).
    double lastMs = 0.0;
    double lastEndMs = 0.0;
    // The path that first moved it ("align-cues", "cue-offset",
    // "analyse-again", ...) and when; the path that last moved it, and
    // when ("first moved by the cue offset fix, then by Align").
    std::string movedBy;
    std::string lastBy;
    std::int64_t firstUnix = 0;
    std::int64_t lastUnix = 0;

    friend bool operator==(const CueOrigin &, const CueOrigin &);
};

struct CueOrigins
{
    std::string pathKey;
    // The audio file from the stick's root ("/Contents/..."), for a person
    // reading the file and for a listing.
    std::string stickPath;
    // Oldest first. A line is never removed by a move: one whose cue the
    // DJ moved since stays as history and never matches again.
    std::vector<CueOrigin> cues;

    friend bool operator==(const CueOrigins &, const CueOrigins &) = default;
};

// `record` with one library's move added: `before` is the library's whole
// cue list as read just before the write, `after` the list written, both
// on the library's own timeline (see above). For every cue that moves
// (start or loop end by more than CueOriginWithinMs):
//
// - a line of that library with the cue's kind, pad and loop flag whose
//   last place is where the cue is now is Seabass's own earlier move: only
//   its last place changes, the origin stays (first position wins);
// - otherwise nobody recorded the place the cue has now, or the cue is no
//   longer where Seabass left it (moved on a player, by a new rekordbox
//   export, by a sync): that place is the DJ's, and a new line starts
//   there.
//
// Cues that do not move change nothing. `nowUnix` stamps the lines.
//
// With CueOriginLines::ContinueOnly a cue no line knows adds none.
CueOrigins withCueMoves(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &before,
                        const std::vector<CuePoint> &after, const std::string &movedBy, std::int64_t nowUnix,
                        CueOriginLines lines = CueOriginLines::StartNew);

// What else of a line goes back where nothing says who gave the cue the
// name or colour it has now: by itself it stays.
struct CueOriginLook
{
    bool name = false;
    bool colour = false;
};

// A track's record as a Metadata Backup kept it (#149).
struct BackedUpCueOrigins
{
    CueOrigins record;
    // Kept from another stick, for a file at the same place.
    bool ofAnotherStick = false;
    // The records other sticks kept of the file, the newest first, asked
    // after `record` cue by cue (#269): the one backup may hold the cue from
    // one stick and the record of the page's from another.
    std::vector<CueOrigins> otherSticks;
};

// withCueMoves() for a track whose record the stick lost and a Metadata
// Backup kept (`backedUp`, #149), one library's lines at a time: a line
// that left a cue of `before` where it is goes on from there, and a cue of
// `after` no other line left where it goes gets the line that did. So a cue
// put back where Seabass had moved it has the DJ's first place with it, and
// one the DJ placed since keeps its own.
//
// Only the places are the line's. Its name and colour become those of the
// cue written, else of the cue on the stick, where either has any: the DJ
// may have changed them since the line was. `movedBy` is then its last
// path. A line whose cue is back at its first place is left out, and
// another stick's line where this stick has the cue at that place already.
//
// Two more (#269), each worse in a rare case the data cannot tell apart from
// the many it puts right, both accepted on 19 Dec:
//
// - A line of the stick's record that starts where a line of this stick's
//   backup ended gets that one's first place: the stick lost its record in
//   between, and the line would otherwise go on as "there to there".
// - `backedUp.otherSticks` are asked cue by cue after `backedUp.record`, as
//   another stick's lines: for a cue no record asked before knows.
CueOrigins withBackedUpLines(const CueOrigins &record, const BackedUpCueOrigins &backedUp, const std::string &library,
                             const std::vector<CuePoint> &before, const std::vector<CuePoint> &after,
                             const std::string &movedBy, std::int64_t nowUnix,
                             CueOriginLines lines = CueOriginLines::StartNew);

// The record a backup keeps in place of `kept`, for one library: the
// stick's, after the lines of `kept` it lacks whose cues are where they left
// them, on the stick (`now`) or in the backup (`stored`, on the library's
// timeline); and after those that ended where one of its lines starts, the
// stick having lost its record in between. withBackedUpLines() joins these.
CueOrigins withLinesKept(const CueOrigins &record, const CueOrigins &kept, const std::string &library,
                         const std::vector<CuePoint> &now, const std::vector<CuePoint> &stored);

// `record`, the backup's for a file, with the lines of `otherName`, its one
// for the name the file had before (#269), except where a line of `record`
// has the same first place, ends where it ends, or meets it: starts where it
// ends, or ends where it starts. They go first, so a line of the file's own
// counts before them.
CueOrigins withLinesOfOtherName(const CueOrigins &record, const CueOrigins &otherName);

// What putting a library's cues back where the DJ set them gives.
struct CueOriginsRestore
{
    // `now` with every cue the record knows at its last place put back at
    // its origin: start, loop end, colour and name; kind and pad as matched.
    // A name or colour the DJ gave the cue or took away since stays (#239,
    // #261).
    std::vector<CuePoint> cues;
    // How many went back.
    int restored = 0;
};
//
// `chosen`, when given, names the lines (by their index in record.cues)
// whose cues go back; a cue another line left where it is stays there.
// Which line left which cue is decided the same either way. `also` says
// what a person asked for of a name or colour that may be the DJ's own.
CueOriginsRestore restoredCues(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &now,
                               const std::function<bool(std::size_t line)> &chosen = {},
                               const std::function<CueOriginLook(std::size_t line)> &also = {});

// For a path that puts cues back by a rule of its own (Restore original
// analysis): `after` is `now` with cues moved, index for index. Every cue
// of `now` that a line left where it is and whose entry Seabass encoded
// afresh (CuePoint::bareSeabassEntry) gets in `after` the line's name, and
// its colour where it has none, when it ends up at the line's first place
// (CueFallbackToleranceMs): a build before #239 lost them. A colour
// it has stays, as somebody gave it. How many cues got something.
int giveLostNamesBack(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &now,
                      std::vector<CuePoint> &after);

// `updated` as it goes on the stick before the cues it records do (#241):
// with the lines of `was` the move changes as they were, each directly
// before the line that goes on from it: of two lines that left a cue at one
// place the later counts, and that stays so. A save stopped in between leaves a cue at its old place or its new
// one, and a line for both. The save takes the old lines out when it ends;
// left there, they say nothing (cueOriginStandings()) and the next move of
// the cue drops them.
CueOrigins cueOriginsAhead(const CueOrigins &was, const CueOrigins &updated);

// Where each line of one library stands against the cues the stick holds
// now (`now`, on the library's own timeline), for a page that lists them:
//
// - Away: its cue is where Seabass last left it, and that is not the DJ's
//   place (or not the DJ's colour or name): restoredCues() puts it back;
// - Back: its cue is where Seabass last left it, which is the DJ's place
//   (put back, or moved back onto it): nothing to do;
// - MovedSince: no cue is where Seabass last left it: the DJ moved it on
//   a player since (or took it away), and that place is the DJ's again.
//   Never put back.
//
// A line whose last place no cue is at, with a cue at its first place, is
// Back: the save that wrote it stopped before it moved the cue, or the DJ
// moved it back. One whose first place is that of a line still followed
// is left out: a stopped save's other line of the same cue.
enum class CueOriginStanding { Away, Back, MovedSince };
struct CueOriginLineState
{
    std::size_t line = 0;  // into record.cues
    CueOriginStanding standing = CueOriginStanding::MovedSince;
    // The cue of `now` it left, for Away and Back.
    std::optional<std::size_t> cue;
    // Away: the cue as restoredCues() puts it back, `changes` where that
    // is not as it is; and whether the line has another name or colour
    // while the cue's may be the DJ's own (nothing on the stick says who
    // gave it): a page offers those apart (CueOriginLook), off by default.
    CuePoint back;
    bool changes = false;
    bool offersName = false;
    bool offersColour = false;
};
// Lines of `library` only, in the record's order.
std::vector<CueOriginLineState> cueOriginStandings(const CueOrigins &record, const std::string &library,
                                                   const std::vector<CuePoint> &now);

// Where the hot cues of `written` stood on the stick before a restore put
// them back onto a set whose .EXT was gone (#377): the .DAT still holds
// hot cues, but rekordbox writes one cue in the .DAT and the .EXT at
// different places (52 ms on every pad of one real track), so the .DAT
// is not compared with `written` itself. It is compared with
// `datAtBackup`, the .DAT's list the Metadata Backup kept beside the cues
// it restores: the offset is in both and cancels. A hot cue whose pad the
// two lists hold once each, alike in being a loop or not, and whose start
// or loop end moved by more than CueOriginWithinMs, stands that much away
// from where `written` puts it. Every other cue (memory cues, a pad a list
// lacks or holds twice, a cue written where the .DAT now has it) stands
// where `written` puts it: no move to record.
//
// Known limit: Seabass's own cue writer puts a cue at one place in both
// files. A set Seabass rewrote after the backup holds a .DAT without
// rekordbox's offset, so a cue moved by that write gets a line whose
// first place is off by the offset (tens of ms) from the real one. A cue
// the write left where the backup has it is caught by the rule above
// (written where the .DAT now has it) and gets no line.
std::vector<CuePoint> placesBeforeByDat(const std::vector<CuePoint> &written, const std::vector<CuePoint> &datNow,
                                        const std::vector<CuePoint> &datAtBackup);

}  // namespace seabass::domain
