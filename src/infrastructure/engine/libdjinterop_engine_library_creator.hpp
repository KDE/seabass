// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"

namespace seabass::infrastructure::engine
{

// Which Engine OS/DJ software generation a freshly created library
// declares itself as. Real hardware firmware compatibility with a given
// schema generation varies by unit and firmware version in ways this
// project has no documented, verified matrix for -- exposed as a real,
// user-visible choice rather than a silent guess, so a mismatch on real
// hardware can be fixed by trying another generation instead of needing
// code changes. See EngineLibraryCreator's own class comment.
enum class EngineSchemaGeneration
{
    V1,  // Engine OS 1.x / older standalone hardware generations
    V2,  // Engine OS 2.x
    V3,  // Engine OS 3.x / newest Engine DJ desktop and hardware generations
};

// Why one source playlist or folder is not in the new library (#326).
// Only a node that has no place to go, or that Engine itself refuses, is
// left out; a name Engine cannot hold as it is gets a changed name instead
// (see PlaylistRenamed).
enum class PlaylistNotCreatedWhy
{
    ParentNotInSource,  // its parent id is not in the source's tree
    InParentCycle,      // the source lists it inside itself (a parent cycle)
    FolderNotCreated,   // its folder was not created, so it has no place
    NotInSourceTree,    // a track lists it, but the source's playlist list does not
    NoFoldersInThisEngine,  // Engine 1.x holds no folders, so no sub-playlist
    CreateFailed,       // Engine refused it for a reason not foreseen here
};

struct PlaylistNotCreated
{
    std::string path;  // spelled "Folder/List", for display only
    PlaylistNotCreatedWhy why = PlaylistNotCreatedWhy::CreateFailed;
    // Set when a PlaylistEntryNotAdded names this playlist with its tracks:
    // that sentence already gives the path and the reason, so a summary
    // shows only it and not this line as well.
    bool tracksNamed = false;
};

// One calm line for a left-out playlist: its path and the reason, e.g.
// "Gone/Orphan (its folder is not in the source)".
std::string describePlaylistNotCreated(const PlaylistNotCreated &entry);

// A source playlist or folder created under another name, because Engine
// could not hold its own (#326): nothing in it is lost, it is only called
// differently.
struct PlaylistRenamed
{
    std::string path;        // the source's spelled path, for display only
    std::string folderPath;  // its parent's spelled path, empty at the top
    std::string newName;     // the name it has in the new library
    bool folder = false;
    bool sameNameInFolder = false;  // a sibling already had the name: "Name (2)"
    bool semicolon = false;         // ";" became "," (Engine takes no ";")
    bool unnamed = false;           // the source name was empty
};

// One calm sentence, e.g. "Twin was renamed to Twin (2), because another
// playlist in that folder has the same name".
std::string describePlaylistRenamed(const PlaylistRenamed &entry);

// A track the new library's playlist did not take (#339). Mostly it is a
// track listed more than once in one source playlist: Engine keeps one
// entry per track in a playlist and refuses the rest. Named here, not lost
// without a word. One entry per (playlist, track), however often it repeats.
struct PlaylistEntryNotAdded
{
    std::string playlistPath;  // the source playlist's spelled path, for display only
    std::string trackTitle;    // the track's title, its file name when it has none
    std::string artist;        // empty when the track has none
    int extraCopies = 0;       // copies refused as duplicates: 1 means "twice"
    // When Engine refused tracks for another reason: how many, for this
    // playlist (title and artist then stay empty). Every raw reason is also
    // logged (ProgressReporter::warn); the sentence shows the first one.
    int failedTracks = 0;
    std::vector<std::string> failedExamples;  // up to 3 of their titles
    std::string failedReason;                 // the first refusal's text, trimmed; shown with the sentence
    // When the playlist itself could not be created (#336): its tracks are
    // in the library, but there is no playlist to add them to, and this
    // says which one and why (the playlist is named in
    // playlistsNotCreated too). Counted and exemplified like failedTracks.
    bool playlistNotCreated = false;
    PlaylistNotCreatedWhy notCreatedWhy = PlaylistNotCreatedWhy::CreateFailed;
};

// One calm sentence, e.g. "Song One by Artist is in Techno/Peak Time twice.
// Engine keeps one entry, so you can remove the extra ones in rekordbox if you like".
std::string describePlaylistEntryNotAdded(const PlaylistEntryNotAdded &entry);

// One sentence for the cover images that opened but could not be read whole
// and were left out (#296): names the first five, then "and N more", and
// says what to do next. Empty for an empty list. The caller logs every path.
std::string describeCoversNotReadWhole(const std::vector<std::string> &covers);

// The same for the tracks created without their cues, by title, because
// nothing gave their file's sample rate (#433). Empty for an empty list.
std::string describeCuesLeftWithoutRate(const std::vector<std::string> &titles);

// One file or folder the copy of a new library made on its target, as
// the copy recorded it (#232). A stick pulled in the copy keeps whatever
// of it reached the stick: a file may come back shorter than what was
// sent into it, or not at all, but never bigger, and never with a time
// outside the stretch it was written in.
struct MadeOnTarget
{
    std::string path;  // UTF-8
    bool folder = false;
    // Files: the bytes sent into it. What reached the stick is no more.
    std::uintmax_t bytesSent = 0;
    // Files: the clock right before it was opened and once the copy had
    // done with it (closed, or stopped). Its time on the stick lies in
    // between, give or take what the filesystem rounds to.
    std::filesystem::file_time_type openedAt{};
    std::filesystem::file_time_type doneAt{};
};

// What is on the target now of what one copy made there.
struct MadeOnTargetFound
{
    // The listed paths still there: files first, then folders, deepest
    // first. What a Carry On removes, in the order it removes it.
    std::vector<std::string> present;
    // Not empty when anything is not as the copy left it: a file bigger
    // than what was sent, a time outside its stretch, a file where a
    // folder was or the other way round, anything in a folder the copy
    // made that the copy did not make, or a place that could not be looked
    // at. Says what is there; nothing is removed then.
    std::string refusal;
};

// Looks at each listed path. Never removes anything and never throws. A
// listed path that is gone is fine: it never reached the stick, or the
// copy took it back.
MadeOnTargetFound findMadeOnTarget(const std::vector<MadeOnTarget> &made);

// Looks again (findMadeOnTarget) and, only when all of it is as the copy
// left it and every path there now is in `shown` (the list the user said
// OK to), removes it: files, then folders deepest first, each folder only
// while it is empty. Answers empty when it is all gone, or the refusal,
// or what went wrong and what is still there.
std::string removeMadeOnTarget(const std::vector<MadeOnTarget> &made, const std::vector<std::string> &shown);

struct EngineLibraryCreationResult
{
    // The copy onto `directory` began: from here on the target may have
    // been changed, even when the copy failed and took back what it made
    // (a stick pulled mid-copy may keep part of it). False for every end
    // before it (a refusal, a failure or a cancel while building in
    // scratch), which leaves `directory` as it was (#232).
    bool copyBegan = false;
    // Once the copy began: every file and folder it made on `directory`,
    // whether it took it back or not (a stick pulled mid-copy cannot be
    // asked). Only these, and only as recorded, may a Carry On remove.
    std::vector<MadeOnTarget> madeOnTarget;
    int tracksCreated = 0;
    int tracksSkipped = 0;  // e.g. no resolved local file to reference
    // Tracks created without an artist, album or key export.pdb holds but
    // could not read (Track::namesUnread, #506).
    int tracksWithNamesUnread = 0;
    // Tracks created without a cover export.pdb names but could not read
    // (Track::artworkUnread, #508).
    int tracksWithArtworkUnread = 0;
    // Tracks created without cues or a comment export.pdb holds but could
    // not read (Track::cuesDamaged, Track::commentUnread, #508).
    int tracksWithCuesUnread = 0;
    int tracksWithCommentUnread = 0;
    int cuesCopied = 0;
    // Tracks created without their cues (describeCuesLeftWithoutRate()).
    std::vector<std::string> cuesLeftWithoutRate;
    // Cues not copied because the MP3 lead-in shift (#50) left nothing
    // Engine can hold: a memory cue at or before Engine's 0, a loop that
    // ends there. The same rule, and the same counts, as
    // LibdjinteropEngineCueWriter's.
    int memoryCuesDroppedByLeadInShift = 0;
    int loopsDroppedByLeadInShift = 0;
    int playlistsCreated = 0;  // folders included; they are playlists too
    // Source playlists and folders created under a changed name (#326):
    // a second sibling of one name becomes "Name (2)", a ";" becomes ","
    // and an empty name "Untitled playlist". Named here, not done quietly.
    std::vector<PlaylistRenamed> playlistsRenamed;
    // Source playlists and folders that could NOT be created in the new
    // library, spelled by their paths: a node whose parent is missing or
    // that sits inside itself has no place to go, and neither has its
    // children. Counted and named here, never dropped or silently moved to
    // the top level (#326).
    std::vector<PlaylistNotCreated> playlistsNotCreated;
    // Tracks that appear more than once in one source playlist (Engine keeps
    // one entry, the extra ones are not added), playlists that refused
    // tracks for another reason (#339), and tracks whose playlist could not
    // be created at all (#336). Named here, not dropped quietly.
    std::vector<PlaylistEntryNotAdded> playlistEntriesNotAdded;
    int artworkCopied = 0;     // tracks that ended up with a cover
    // Cover images that opened but did not read whole, by their paths, each
    // once: left out, since part of one would go onto the stick (#296), and
    // named, since the disk they are on may be failing.
    std::vector<std::string> coversNotReadWhole;
    int tracksLeftForDeviceAnalysis = 0;  // tracks the player is asked to analyse itself
    int tracksTotal = 0;       // what was asked for, created or not
    // The rekordbox sequence this library was recorded as imported from
    // (see create()'s rekordboxLibrarySequence). False when none was
    // given, or when the schema has no place for it -- in which case a
    // player may offer to import the rekordbox library on first insert.
    bool rekordboxImportRecorded = false;
    bool cancelled = false;    // stopped via the token; nothing was written to `directory`
    std::string errorMessage;  // empty on success
};

// Creates a brand-new Engine Library database from scratch (via
// djinterop::engine::create_database()) and populates it from an
// already-scanned track list, typically read from a rekordbox export on
// the same stick. This is the first feature in this codebase that
// fabricates an entire new database + directory structure rather than
// modifying an existing, already-recognized one. It was gated as
// experimental until 2026-11-19, see docs/experimental-features.md.
//
// Deliberately narrow for this first version. Carried over: title,
// artist, BPM, key (parsed via rekordbox_key_parser.hpp), duration,
// bitrate, rating, comment, file size, hot + memory cues (the same cue
// conversion LibdjinteropEngineCueWriter uses, applied directly to each
// track's own snapshot before it's created -- see the .cpp's own comment
// for why that matters for a bulk import specifically), and a *simple*,
// approximate two-point beatgrid computed from BPM and duration alone
// (assumes the track starts exactly on a downbeat at sample 0 -- not
// always true, but a reasonable approximation absent a real per-beat
// grid read from rekordbox's own analysis data, which this project
// doesn't parse yet despite the underlying Kaitai spec already defining
// that section), and the source's playlists, rebuilt from the source
// tree's own nodes (see the playlistTree parameter) with each track at
// the position the source recorded.
//
// Cover art comes across too, written the way Engine stores it rather
// than through libdjinterop, whose album_art API is unfinished (its
// header is marked "TODO - implement rest of album_art class") and whose
// track_snapshot has no artwork field at all: the image goes under the
// library's own Artwork/ folder, named by its hash, with a matching
// AlbumArt row. The source is the cover the rekordbox side already
// resolved, which is a file on the same stick.
//
// Deliberately NOT carried over in this version: a real per-beat grid,
// and waveform data (reading rekordbox's own waveform preview already
// works elsewhere in this project, but no rekordbox->Engine waveform
// format conversion exists yet). Rather than leave the player with an
// empty waveform for ever, the created tracks are handed to it the way
// Engine's own rekordbox import hands over its own: marked unanalysed,
// with the analysis columns empty, so the player runs its own analysis
// and draws the waveform with Denon's algorithms. The beatgrid is part
// of that analysis and is recomputed with it. A caller that has
// rekordbox's analysis to give the rows (Create Engine Library with
// Preferences' switches on, gui::runEngineLibraryCreation()) does so in
// create()'s beforeCopy step, on those unanalysed rows.
class EngineLibraryCreator
{
public:
    // One row create() made: the track it came from (an index into the
    // `tracks` it was given) and the row's id in the new library.
    struct CreatedRow
    {
        std::size_t trackIndex = 0;
        std::int64_t engineTrackId = 0;
    };
    // Work on the finished library while it is still the scratch copy
    // (`scratchLibrary`, its "Engine Library" folder), after every row is
    // made and marked for the player's analysis, before anything reaches
    // the stick: Create Engine Library's copy of rekordbox's analysis.
    // Anything it writes goes to the stick with the rest, in the one copy.
    // Throwing fails the creation with the stick untouched; throwing
    // application::OperationCancelled cancels it, the same.
    using ScratchLibraryStep =
        std::function<void(const std::string &scratchLibrary, const std::vector<CreatedRow> &rows)>;

    // What an audio file says its sample rate is, in Hz, or nothing when
    // it cannot say. Given the track's absolute file path. The shape of
    // LibdjinteropEngineReader::SampleRateSource.
    using SampleRateSource = std::function<std::optional<double>(const std::string &absoluteFilePath)>;

    // directory: where to create the new "Engine Library" folder,
    // typically the stick's own root (sibling to "PIONEER"/"Contents").
    // Refuses (returns a populated errorMessage, creates nothing) if a
    // database already exists there -- this never overwrites an existing
    // Engine Library.
    //
    // reporter: two sequential phases, each its own start()/tick()/finish()
    // run -- "Creating Engine Library" (once per track, against a fast
    // local scratch copy of the database) then "Copying to stick" (the one
    // pass that actually writes to `directory`, see the .cpp's own comment
    // for why the database isn't built there directly). A library of any
    // real size takes long enough that silently doing nothing visible looks
    // indistinguishable from a genuine hang. Defaults to NullProgressReporter
    // for callers (tests) that don't care.
    //
    // cancel: checked between two tracks of the first phase. A cancel
    // there throws the scratch build away and returns with `cancelled`
    // set and nothing created at `directory`. The second phase honours
    // it too, between two chunks of the copy and once more right before
    // the final flush: whatever the copy had already put at `directory`
    // is removed again before returning. Only a cancel that arrives
    // while that final flush is running comes too late, and the library
    // is finished.
    //
    // rekordboxLibrarySequence: the sequence export.pdb carried when
    // `tracks` were read from it (issue #42). A library made from that
    // export IS an import of it, and Engine records the sequence it last
    // imported in Information.lastRekordBoxLibraryImportReadCounter; left
    // at libdjinterop's 0, a player offers on the very first insert to
    // import the rekordbox library over the one just created. Measured:
    // TESTRIG_2's export at 513, a library created from it at 0.
    //
    // beforeCopy: see ScratchLibraryStep; none by default.
    //
    // The copy onto `directory` puts the database files last, so a copy
    // that stops part way never leaves a database whose rows name overview
    // files it has not copied yet.
    //
    // playlistTree: the source's own playlist tree, one node per
    // playlist/folder with id, parent id, leaf name and sort order
    // (rekordboxPlaylistTree). No default: a caller that leaves it out
    // would silently lose every playlist, so each one says what it has
    // (an empty tree for a source without playlists). The new library's
    // tree is built from these nodes, never from the joined paths in
    // PlaylistMembership::name: two source playlists can share a path,
    // and a "/" in a name is part of the name, not a folder chain.
    // Memberships are placed by their playlistId. A name Engine cannot
    // hold as it is is changed (playlistsRenamed); whatever cannot be
    // created, nodes and memberships whose id is not in the tree
    // included, is named in EngineLibraryCreationResult::playlistsNotCreated.
    //
    // sampleRateSource: the rate each cue is converted at, for a file
    // whose rate the creator cannot read itself. Engine stores a cue as a
    // sample offset at the file's own rate; an MP3's comes from its frame
    // header, any other file's from here or its own start. When none can
    // say, the track is created without its cues and named
    // (EngineLibraryCreationResult::cuesLeftWithoutRate).
    static EngineLibraryCreationResult create(const std::string &directory,
                                               const std::vector<domain::Track> &tracks,
                                               EngineSchemaGeneration schemaGeneration,
                                               const std::vector<domain::PlaylistInfo> &playlistTree,
                                               application::ProgressReporter &reporter =
                                                   application::NullProgressReporter::instance(),
                                               const application::CancellationToken &cancel =
                                                   application::CancellationToken::none(),
                                               std::optional<std::uint64_t> rekordboxLibrarySequence = std::nullopt,
                                               const SampleRateSource &sampleRateSource = {},
                                               const ScratchLibraryStep &beforeCopy = {});
};

}  // namespace seabass::infrastructure::engine
