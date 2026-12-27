// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/playlist_file.hpp"
#include "domain/track_import_plan.hpp"

// The playlists of a Track Import (#461): the playlist files found in the
// folders offered, what each would become on the stick, and what the
// import dialog counts. Pure: the files come in read and resolved
// (readPlaylistFile, resolvePlaylist), nothing here touches a disk or Qt.
//
// Every playlist goes to the top level of the stick, also one found in a
// subfolder, under its file's name. Each starts ticked; a track it names
// from outside the import folder starts unticked.
//
// What happens to a member's file (copied, used where it is, already on
// the stick) is not decided here: the import plan decides it, and
// takePlanAnswers() hands its answer in per file.
//
// Names are compared as the stick's playlist editing compares them
// ("There is already a playlist or folder that reads ..."): title for
// title, folders counted, a name with its accent stored another way the
// same name (#512, application::comparePlaylistNames), capitals another
// one; a name made from a file name is composed first (NFC). Two kinds of clash are kept apart. Two files of
// one name in this import: the later becomes "Name (2)" by itself, with a
// number the stick has not got either. A name the stick has already: the row asks "Add
// the missing tracks to it" or "Make a second one: Name (2)", with no
// default, and ready() is false until every ticked row that asks is
// answered.
namespace seabass::gui
{

// A top-level node of the stick, by name, in any of its libraries.
struct StickPlaylistNode
{
    std::string name;
    // A folder in at least one library: it takes no tracks, so a row of
    // that name may only make a second one, and still asks.
    bool folder = false;
    // The libraries that have a node of this very spelling (#512): one
    // name stored two ways in one library is two playlists or folders.
    // Empty: not known, taken for one per library.
    std::vector<std::string> libraries;
};

// The answer to a clash with the stick: the same three as
// PlaylistExportChoices::Existing.
enum class StickClashAnswer {
    Ask,
    // Its missing tracks go to the end of the stick's playlist.
    AddMissing,
    // A new playlist at the top level, named `secondName`.
    NewName,
};

// The name a playlist file gives when its own is blank or only dots.
inline constexpr const char *FallbackPlaylistName = "Playlist";

// One playlist file as the walk found it. `resolved` is always what
// resolvePlaylist() gave for the file, also for a refused one (whose
// entries are empty then): it carries the file and its name.
struct FoundPlaylist
{
    domain::ParsedPlaylist parsed;
    domain::ResolvedPlaylist resolved;
};

// A file the playlist names, in the order it first names it.
struct PlaylistImportMember
{
    std::string path;          // absolute, the resolver's sourceFile
    std::string displayTitle;  // the entry's #EXTINF / title text
    domain::EntryMatch match = domain::EntryMatch::Exact;
    // Not a file of the import (EntryMatch::Outside). Starts unticked.
    bool outsideFolder = false;
    // Found, but not by name alone, or outside (entryNeedsCheck): the
    // dialog marks it.
    bool needsCheck = false;
    bool ticked = true;
    // The import plan's entry for `path`, once takePlanAnswers() ran;
    // empty when the plan has none for it.
    std::optional<domain::ImportPlanEntry> plan;
};

// An entry that names no file the import can take: Missing, Unsure,
// Stream or NestedPlaylist, with the entry as written.
struct PlaylistImportProblem
{
    domain::PlaylistEntryText entry;
    domain::EntryMatch match = domain::EntryMatch::Missing;
    std::vector<std::string> unsureOf;  // Unsure: the files that fit
};

struct PlaylistImportRow
{
    std::string file;  // the playlist file, absolute
    // The file's name, composed and without spaces at its ends
    // (FallbackPlaylistName when blank), with
    // "(2)" ... when an earlier file of this import has it, the number
    // free of the stick's names too: the name the row wants.
    std::string wantedName;
    // On the stick: wantedName; the stick's playlist (AddMissing, or
    // already on the stick); secondName (NewName); empty while it asks.
    std::string name;
    // Non-empty: the file could not be read. Its row has no name then:
    // the dialog shows `file`.
    std::string refusal;
    // False and fixed for a refused file, one with no members ("no tracks
    // found") and one already on the stick; otherwise the person's own
    // tick, kept while the row is on the stick and given back after.
    bool ticked = true;
    // The stick's node of wantedName; empty: no clash with the stick.
    std::string stickName;
    bool stickNodeIsFolder = false;  // AddMissing is not offered then
    // A library of the stick has the name stored two ways, its accent
    // composed and not (#512): two that look the same, and which one the
    // tracks are for is not known. AddMissing is not offered then either.
    bool stickSpelledTwoWays = false;
    StickClashAnswer answer = StickClashAnswer::Ask;
    // What NewName names it: free of the stick's names and of every other
    // row's names, whatever the answers. Empty without a clash.
    std::string secondName;
    // Every member is in the stick's playlist of that name already
    // (takeStickPlaylistContents, takePlanAnswers): nothing to ask or do.
    bool alreadyOnStick = false;
    // Ticked, but no ticked member the plan puts in (unticked, unanswered,
    // not imported): the playlist is not made, counted as no tracks found,
    // and asks nothing. Also true for a file with no member.
    bool nothingToAdd = false;
    std::vector<PlaylistImportMember> members;
    std::vector<PlaylistImportProblem> problems;  // file order
    std::size_t duplicates = 0;          // entries naming a member again
    std::size_t entriesWithoutFile = 0;  // xspf tracks with no location
};

// What the dialog shows, for every row (counts()) or one (countsOf()).
// The playlist counts are over the rows; in counts() the rest are over
// the ticked rows, in countsOf() over the row ticked or not. The track
// counts are distinct files.
struct PlaylistImportCounts
{
    std::size_t playlists = 0;
    std::size_t playlistsTicked = 0;  // ticked and made: something to add
    std::size_t playlistsRefused = 0;
    // Readable, but no member, or ticked with nothing to add.
    std::size_t playlistsNoTracks = 0;
    std::size_t playlistsAlreadyOnStick = 0;
    std::size_t clashes = 0;      // ticked rows that clash with the stick
    std::size_t clashesOpen = 0;  // of those, not answered yet
    // Ticked members the plan imports or finds on the stick (Import,
    // AlreadyOnStick, OfferedTwice): summed per playlist, and as files.
    std::size_t entries = 0;
    std::size_t tracks = 0;
    // Ticked files the plan has no answer for, and ones it does not import
    // (any other verdict). Neither is in entries or tracks.
    std::size_t tracksUnanswered = 0;
    std::size_t tracksNotImported = 0;
    // Files of the import folder ticked in none of the ticked playlists.
    std::size_t tracksUnticked = 0;
    // Files outside the import folder, ticked or not: what the box "Also
    // copy the tracks outside the folder" offers, which start unticked.
    std::size_t outsideFolder = 0;
    std::size_t outsideTicked = 0;  // of those, ticked in a ticked playlist
    // Files marked and ticked in a ticked playlist, outside ones included.
    std::size_t needsCheck = 0;
    std::size_t missing = 0;
    std::size_t unsure = 0;
    std::size_t streams = 0;
    std::size_t nested = 0;
    std::size_t duplicates = 0;
    std::size_t withoutFile = 0;
};

// A playlist the import writes (playlistsToWrite()): by the name it has
// on the stick, made new or, `addToStick`, the stick's own that the
// missing tracks are added to; its files by the plan's source path, in
// the playlist file's order.
struct PlaylistToWrite
{
    std::string name;
    bool addToStick = false;
    std::vector<std::string> sources;
};

// The plan's entry for an absolute source path, or none.
using PlaylistPlanAnswer = std::function<std::optional<domain::ImportPlanEntry>(const std::string &absolutePath)>;

class PlaylistImportSection
{
public:
    // Rows go shallowest file first, then by pathKey of the file, then by
    // the file as spelled. A name an earlier row wants already becomes
    // "Name (2)", "Name (3)" ..., the first that neither the rows nor the
    // stick have; a refused file takes no name. A row whose
    // wantedName is among `stickTopLevel` clashes with the stick.
    // `pathKey` (normalizedPathKey) orders the files and compares the
    // stick's track paths. Throws std::invalid_argument without it.
    PlaylistImportSection(std::vector<FoundPlaylist> found, std::vector<StickPlaylistNode> stickTopLevel,
                          std::function<std::string(const std::string &)> pathKey);

    const std::vector<PlaylistImportRow> &rows() const;

    // False, and nothing changes, for a row or member out of range, or a
    // row that cannot be ticked (see PlaylistImportRow::ticked).
    bool setPlaylistTicked(std::size_t row, bool ticked);
    bool setMemberTicked(std::size_t row, std::size_t member, bool ticked);
    // Every member from outside the import folder, of every row, at once
    // (the dialog's outside box): one settle for them all. False when none.
    bool setOutsideTicked(bool ticked);
    // How often the names and ticks were worked out again: for a test to
    // see that a batch is settled once.
    std::size_t settleCount() const { return m_settles; }

    // False, and nothing changes, for a row without a clash, one already
    // on the stick, or AddMissing against a folder.
    bool setStickAnswer(std::size_t row, StickClashAnswer answer);

    // True once takePlanAnswers() and takeStickPlaylistContents() have
    // both been given, and every ticked row that has something to add and
    // clashes with the stick is answered.
    bool ready() const;

    // The ticked members of the ticked playlists, each file once, in the
    // order the rows first name them: what the import is offered. Not
    // filtered by the plan's answers (it is what the plan is asked about):
    // the caller writing a playlist takes, per row, only the ticked members
    // whose plan puts them in, and makes no row with nothingToAdd.
    std::vector<std::string> offeredPaths() const;
    // The ticked members from outside the import folder of the ticked
    // rows, each file once, in the order the rows first name them: what
    // the import is offered beside the folders.
    std::vector<std::string> outsidePathsTicked() const;
    // What the import writes, row by row: every ticked row with something
    // to add that is not on the stick already and asks nothing, with its
    // ticked members the plan puts in. Empty until ready().
    std::vector<PlaylistToWrite> playlistsToWrite() const;

    // Asks `answer` once per distinct member path, of every row, and keeps
    // what it gives in each member's `plan`.
    void takePlanAnswers(const PlaylistPlanAnswer &answer);

    // The tracks of the stick's playlists: per playlist name (as the stick
    // spells it), the pathKey of each audio file it holds, absolute. A row
    // is already on the stick when every member is on the stick, among
    // those: by the plan, AlreadyOnStick at existingPath, or an Import in
    // place at `stickRoot` + destination. A name not given is not known: the
    // row asks; so does an in-place member without `stickRoot`.
    void takeStickPlaylistContents(std::map<std::string, std::set<std::string>> trackKeysByName,
                                   std::string stickRoot = {});

    PlaylistImportCounts counts() const;
    PlaylistImportCounts countsOf(std::size_t row) const;  // all zero out of range

private:
    void settle();
    PlaylistImportCounts countsOver(const std::vector<std::size_t> &rows, bool unticked) const;

    std::vector<PlaylistImportRow> m_rows;
    std::function<std::string(const std::string &)> m_pathKey;
    std::vector<StickPlaylistNode> m_stick;
    std::vector<std::string> m_baseNames;  // per row: the file's name before any number
    std::map<std::string, std::set<std::string>> m_stickContents;
    std::string m_stickRoot;
    std::vector<bool> m_userTicked;  // per row: the person's own tick
    bool m_planGiven = false;
    bool m_contentsGiven = false;
    std::size_t m_settles = 0;
};

}  // namespace seabass::gui
