// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/use_cases/plan_engine_tags.hpp"
#include "application/use_cases/stick_track_keys.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"

namespace seabass::application
{

// Sync after Rekordbox Export's input, put together once for every caller
// (seabass-cli sync-after-export, the GUI's controller): the two catalogs
// as already read, and what only the stick can say, as data. Reading the
// stick is the caller's (infrastructure/local/engine_update_stick_facts
// does it for both); EngineUpdatePlanner::plan never reads a file.
// See docs/sync-after-rekordbox-export-plan.md.
struct EngineUpdateStickFacts
{
    // The directory both catalogs sit in (paths::stickRootForCatalogPath).
    // Track::filePath is made relative to it.
    std::string stickRoot;
    // export.pdb's playlist tree, folders included
    // (rekordbox::rekordboxPlaylistTree).
    std::vector<domain::PlaylistInfo> rekordboxPlaylists;
    // Every Engine playlist and folder with its count at path
    // (engine::listEnginePlaylists).
    std::vector<domain::EnginePlaylistInfo> enginePlaylists;
    // nullopt: the stick has none, and the planner falls back. A baseline
    // that exists and cannot be read is the caller's error to report,
    // never a nullopt here.
    std::optional<domain::RekordboxBaseline> baseline;
    // The record's #sha256 value from the same read as `baseline`, empty
    // without one: the companion's g lines count only when bound to it
    // (readRekordboxBaselineMore with a hash, #368).
    std::string baselineHash;
    // The genres the companion counts for that very record (#368;
    // EngineUpdateInput::genresRecorded and recordedGenres).
    bool genresRecorded = false;
    std::map<std::pair<std::string, std::string>, std::string> recordedGenres;
    // The tracks the DJ deleted from the stick in Seabass
    // (infrastructure::local::deletedTracks).
    std::vector<domain::DeletedTrack> deletedTracks;
    // Whether that could be read: not the same as none deleted.
    domain::DeletionNotes deletionNotes = domain::DeletionNotes::Known;
    // export.pdb's sequence now.
    std::uint64_t currentSequence = 0;
    // Track.pdbImportKey by Engine sourceId (engine::readEnginePdbImportKeys).
    std::map<std::string, std::int64_t> enginePdbImportKey;
    // Whether the stick has a file at a stick-relative path. Unset: every
    // file is taken to be there, which proposes adds for files that are
    // not; a caller with a stick passes fileExistsUnder(stickRoot).
    std::function<bool(const std::string &stickRelativePath)> fileExists;
    // The stick's "<name> tracks" pairings (#361,
    // infrastructure/local/playlist_tracks_children_file), only the
    // "rekordbox" ones: export.pdb's ids. A file that exists and cannot be
    // read is the caller's error to report, never an empty list here.
    std::vector<domain::PlaylistTracksChild> tracksChildren;
    // Set by foldEngineUpdateTracksChildren: the pairs it could not fold,
    // and that it ran, so a second call changes nothing.
    std::vector<domain::PlaylistTracksChild> tracksChildrenGone;
    bool tracksChildrenFolded = false;
    // And the renamed ones (#445), for the planner.
    std::vector<domain::RenamedTracksPlaylist> tracksChildrenRenamed;
    // Set by settleEngineUpdateTrackKeys: the keys of the stick's tracks,
    // which `baseline` and `recordedGenres` then go by too.
    std::shared_ptr<const StickTrackKeys> trackKeys;
    // The files the stick's OneLibrary lists, absolute as Track::filePath
    // (#488): two tracks of almost one name only it shows count for
    // EngineUpdateInput::twoTracksKeys too. Those known already; the rest
    // `readOneLibraryFiles` gives (unset: the stick has no OneLibrary),
    // throwing when it cannot be read. settleEngineUpdateTwinRows asks it
    // only where a rekordbox row and an Engine row of one key write an
    // accent otherwise, the only rows it can tell anything about.
    std::vector<std::string> oneLibraryFiles;
    std::function<std::vector<std::string>()> readOneLibraryFiles;
    // Set by settleEngineUpdateTwinRows: that OneLibrary was asked and
    // could not be read; the keys under which one library lists two tracks
    // of almost one name (and, OneLibrary unread, every key whose rekordbox
    // and Engine rows write an accent otherwise); of those, the ones that
    // count only because OneLibrary was not read; the ones whose one Engine
    // row is none of rekordbox's tracks for certain; and that it ran.
    bool oneLibraryNotRead = false;
    std::set<std::string> twoTracksKeys;
    std::set<std::string> oneLibraryUnreadKeys;
    std::set<std::string> notToldKeys;
    bool twinRowsSettled = false;
    // The My Tags (#369).
    EngineTagFacts tags;
};

// domain::foldTracksChildren over `rekordbox` and the facts' playlists and
// baseline, once: each "<name> tracks" child read back as its folder's
// own tracks. A caller that keeps rekordbox's side for the record the
// save makes (nextBaseline) calls this before taking its copy, so the
// record holds what the plan was made from; buildEngineUpdateInput calls
// it for everyone else.
void foldEngineUpdateTracksChildren(std::vector<domain::Track> &rekordbox, EngineUpdateStickFacts &facts);

// The key of each track of the stick (StickTrackKeys, #474), and the facts'
// record under the same keys, once. After the fold above. A caller that
// makes a record of its own from the same sides calls this first and takes
// trackKeyFunction(facts.trackKeys) for it; buildEngineUpdateInput calls it
// for everyone else. `alsoRecorded`: another record of the stick whose files
// the keys are to hold for.
void settleEngineUpdateTrackKeys(const std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                                 EngineUpdateStickFacts &facts,
                                 const domain::RekordboxBaseline *alsoRecorded = nullptr);

// #490: the facts' twoTracksKeys (application::keysOfTwoTracks over
// rekordbox's, Engine's and OneLibrary's files), once, after the keys
// above; and under each of those keys rekordbox's row of the track
// Engine's one row is (domain::spelledAs()) put first among rekordbox's
// rows of the key, or, Engine without a row of it, the one whose file is
// there (#488 M1). Whatever takes "the first row of a key" (the planner's
// pairing, the record baselineFrom makes) then takes the track Engine's
// row is or gets, never its twin. A caller that keeps rekordbox's side for
// the record calls it before taking its copy; buildEngineUpdateInput calls
// it for everyone else.
void settleEngineUpdateTwinRows(std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                                EngineUpdateStickFacts &facts);

// The tracks the DJ deleted, for the question what they say of one that
// rekordbox lists now. A stick may hold thousands of notes and tens of
// thousands of tracks: each path is made a key once.
class DeletedTracks
{
public:
    explicit DeletedTracks(std::vector<domain::DeletedTrack> tracks);
    DeletedTracks(const DeletedTracks &) = delete;
    DeletedTracks &operator=(const DeletedTracks &) = delete;

    // Of the track at `stickRelativePath`: the same one when the path,
    // artist, title and length all fit; anything between may be it, and so
    // may one of that artist, title and length deleted at another path.
    // nullopt for a track with nothing of a deleted one's.
    std::optional<domain::DeletedBefore> find(const domain::Track &rekordbox, const std::string &stickRelativePath) const;

    // How many paths were made a key so far, in this process.
    static std::uint64_t keysComputedForTesting();

private:
    std::vector<domain::DeletedTrack> m_tracks;
    std::multimap<std::string, const domain::DeletedTrack *> m_byPath;
    std::multimap<std::pair<std::string, std::string>, const domain::DeletedTrack *> m_byName;  // artist, title
};

// `filePath` relative to `stickRoot`, with forward slashes, worked out
// on the strings alone (no filesystem access, so it answers the same for
// a stick that is gone): infrastructure::paths::spellingBelowStickRoot()
// without its leading "/", so the root is compared as that compares it.
// Empty when either is empty or the file is not under the root: such a
// row has no key, and baselineFrom reports it rather than keying it on
// its bare filename.
std::string stickRelativePathOf(const std::string &filePath, const std::string &stickRoot);

// A fileExists predicate for the stick at `stickRoot`: a stat per call,
// true for a regular file at that stick-relative path.
std::function<bool(const std::string &)> fileExistsUnder(const std::string &stickRoot);

// The planner's input: the tracks as given (rekordbox with cues and
// playlists, Engine with cues read at each file's own sample rate), the
// facts above, stickRelativeOf from stickRelativePathOf and pathKeyOf
// from the facts' trackKeys, the keys the baseline has by then.
domain::EngineUpdateInput buildEngineUpdateInput(std::vector<domain::Track> rekordbox,
                                                 std::vector<domain::Track> engine, EngineUpdateStickFacts facts);

// The planner's own pairing (EngineUpdatePlanner::plan): Engine's
// streaming rows left out, then matchTracks within one stick with
// SyncLibraries::stickFiles(), so a row meets its own file's Engine row
// and not a twin copy's (#337), nor, by name, that of another file under
// its path key (#474). Each pair points into the arguments.
std::vector<std::pair<const domain::Track *, const domain::Track *>>
engineUpdatePairs(const std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                  const EngineUpdateStickFacts &facts = {});

// The sentence the page and seabass-cli lead with: what the proposal was
// compared against. With a baseline, the export it was recorded at;
// without one, the first run's rule, each sentence saying what and to
// what. One text, so the two never drift.
std::string engineUpdateIntroText(const domain::EngineUpdateProposal &proposal);

}  // namespace seabass::application
