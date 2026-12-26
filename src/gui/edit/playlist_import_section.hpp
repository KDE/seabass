// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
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
namespace seabass::gui
{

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
    std::string file;     // the playlist file, absolute
    std::string name;     // on the stick: the file's name, made unique
    std::string refusal;  // non-empty: the file could not be read
    bool ticked = true;   // false and fixed for a refused file
    std::vector<PlaylistImportMember> members;
    std::vector<PlaylistImportProblem> problems;  // file order
    std::size_t duplicates = 0;          // entries naming a member again
    std::size_t entriesWithoutFile = 0;  // xspf tracks with no location
};

// What the dialog shows. The playlist counts are over every row; the
// rest are over the ticked playlists only.
struct PlaylistImportCounts
{
    std::size_t playlists = 0;
    std::size_t playlistsTicked = 0;
    std::size_t playlistsRefused = 0;
    std::size_t entries = 0;        // ticked members, summed per playlist
    std::size_t tracks = 0;         // distinct files of those: offeredPaths().size()
    std::size_t outsideFolder = 0;  // members outside the import folder
    std::size_t outsideTicked = 0;  // of those, ticked
    std::size_t needsCheck = 0;     // members marked, outside ones included
    std::size_t missing = 0;
    std::size_t unsure = 0;
    std::size_t streams = 0;
    std::size_t nested = 0;
    std::size_t duplicates = 0;
    std::size_t withoutFile = 0;
};

// The plan's entry for an absolute source path, or none.
using PlaylistPlanAnswer = std::function<std::optional<domain::ImportPlanEntry>(const std::string &absolutePath)>;

class PlaylistImportSection
{
public:
    // Rows go shallowest file first, then by pathKey of the file. A name
    // already taken, by `takenNameKeys` (pathKey of the stick's top-level
    // playlist names) or by an earlier row, becomes "Name (2)", "Name (3)"
    // ... (domain::uniquePlaylistName). A refused file takes no name.
    // Throws std::invalid_argument without pathKey.
    PlaylistImportSection(std::vector<FoundPlaylist> found, std::set<std::string> takenNameKeys,
                          std::function<std::string(const std::string &)> pathKey);

    const std::vector<PlaylistImportRow> &rows() const;

    // False, and nothing changes, for a row or member out of range or a
    // refused row.
    bool setPlaylistTicked(std::size_t row, bool ticked);
    bool setMemberTicked(std::size_t row, std::size_t member, bool ticked);

    // The ticked members of the ticked playlists, each file once, in the
    // order the rows first name them: what the import is offered.
    std::vector<std::string> offeredPaths() const;

    // Asks `answer` once per distinct member path, of every row, and keeps
    // what it gives in each member's `plan`.
    void takePlanAnswers(const PlaylistPlanAnswer &answer);

    PlaylistImportCounts counts() const;

private:
    std::vector<PlaylistImportRow> m_rows;
};

}  // namespace seabass::gui
