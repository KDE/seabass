// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "domain/playlist_tracks_child.hpp"
#include "domain/recorded_my_tags.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

// What Sync after Rekordbox Export proposes for one stick: bring Engine in
// line with what rekordbox changed, decided per item by a three-way merge
// of the recorded baseline (B), rekordbox now (R) and Engine now (E). See
// docs/sync-after-rekordbox-export-plan.md, "The three-way rule" and "The
// fallback without a baseline".
//
//   R equals E                 nothing
//   B equals E, R differs      rekordbox changed it: apply to Engine, checked
//   B equals E, R lacks it,    the export dropped what Seabass wrote:
//     B says Seabass wrote it  restore onto rekordbox, checked
//   B equals R, E differs      Engine changed it: listed as Engine's own, kept
//   all three differ           conflict, unchecked, with the reason
//   no B for the item          the fallback: additions checked, anything
//                              destructive or unattributed a conflict
//
// Cues are items too: each pad (by number) and each memory cue or loop
// (by the baseline's place). Places compare within half a beat
// (cueToleranceFor), colour never counts, junk cues (isJunkCue) are not
// cues, and Engine is read in rekordbox's terms (cuesFromEngine). A dropped
// cue goes back onto rekordbox when Seabass wrote it, comes off Engine when
// rekordbox did, and is a conflict when nobody recorded which. A cue at
// 0:00 rekordbox's export put on a pad where Engine holds a real cue is
// none of these: Engine's cue goes back onto rekordbox over it
// (StartCueOverEngine), the way SyncPlanner::plan decides it. Nor is a
// pad where rekordbox holds nothing of a kind Engine holds there (no cue,
// no loop, or nothing; engineCuesOverEmptyPads): an empty rekordbox pad
// never beats an Engine cue, so Engine's goes back onto rekordbox,
// checked (EngineOverEmptyPad), whatever the baseline says, unless the
// baseline records a cue there as rekordbox's own that rekordbox no
// longer has, which comes off Engine (RekordboxRemoved). A pair with no
// record falls back to what SyncPlanner::plan decides (Sync Cue Points).
// A track's cue changes are one CueEdit per direction.
//
// Playlists are items by export.pdb id, but for a recorded playlist whose
// id rekordbox certainly gave to another item: its delete is an item of
// the plan's own (reusedPlaylistItemKey, rekordbox_baseline.hpp), beside
// the new item's create under the id. rekordbox can hold two playlists
// with one name at one level; Engine cannot (UNIQUE(title, parentListId)
// in m.db). rekordbox playlists that share one path form a group. With a
// baseline, the lowest id of the group the baseline knew at that path is
// paired with Engine's playlist there and planned as any other; the rest
// of the group (all of it without a baseline, and any member whose
// rename lands on a sibling's path) is ONE conflict for the path,
// RekordboxPathShared, keyed by the lowest id among them so a decline
// sticks, its state every one of their member lists, so it comes back
// when one changes. rekordbox's choice: one Engine playlist at the path
// holding the union of their members in rekordbox order (first list
// first), created if Engine has none there; Engine's: leave the path
// alone. No create, membership or delete row is planned for those ids,
// and what lies under them depends on the conflict's key. Folders hold
// no members, so a group of folders is one folder, planned as the paired
// one or the lowest id. Two Engine playlists at one path stay
// EnginePathAmbiguous, one conflict for the whole group.
//
// Pure domain: the planner never reads a file. What only the stick can
// say (does a file exist, how many Engine playlists share a path, each
// Engine row's pdbImportKey) arrives in EngineUpdateInput as data.

// Why a row is in the proposal. Tests assert this; the page shows
// reasonText.
enum class EngineUpdateReason {
    None,
    // B equals E and R differs (the item is rekordbox's change).
    RekordboxAdded,
    RekordboxRemoved,
    RekordboxRenamed,
    RekordboxMoved,    // a member's place in a playlist
    RekordboxChanged,  // a rating, a comment, a pad's cue moved, or several cue changes in one row
    // A track rekordbox lists in a playlist replaces another copy of the
    // same song in Engine's copy of it (sameSong()).
    SameSongCopy,
    // B equals E, R lacks a value B holds with Seabass origin: the export
    // regenerated the file and dropped Seabass's write. Goes back.
    ExportDropped,
    // R holds again the cue rekordbox had before Seabass moved, cleared or
    // took it out (replacedCues, #560): rekordbox's export brought it back
    // from rekordbox's own collection. Engine's goes back over it onto
    // rekordbox, checked.
    ExportBroughtBack,
    // rekordbox's export put a cue at 0:00 on a pad where Engine holds a
    // real cue (startCuesOverEngine, "Ignore cues at 0:00" on): export
    // noise, whatever the baseline says. Engine's cue goes back onto
    // rekordbox over it, checked; never a conflict, never a removal or a
    // move of Engine's cue. With a baseline and without one alike.
    StartCueOverEngine,
    // rekordbox holds nothing of a kind on a pad (no cue, or no loop, or
    // nothing at all) where Engine holds one, and everything rekordbox
    // holds there Engine holds too (engineCuesOverEmptyPads): Engine's
    // goes onto rekordbox, checked, whatever the baseline says, except
    // where the baseline records a cue there as rekordbox's own that
    // rekordbox no longer has (RekordboxRemoved). Never a conflict.
    EngineOverEmptyPad,
    // B holds a value R lacks and nothing recorded who wrote it.
    OriginUnknown,
    // B equals R, E differs.
    EngineOwn,
    // B, R and E all differ.
    BothChanged,
    // No B for the item (the fallback).
    NoBaselineAddition,      // checked
    NoBaselineImportedRow,   // an Engine row with pdbImportKey != 0 rekordbox does not list: conflict
    NoBaselineEngineOnly,    // an Engine row with pdbImportKey 0, an Engine-only playlist: kept
    NoBaselineEngineMember,  // a member only Engine's playlist holds: conflict
    // The two orders of one playlist differ and nothing recorded says
    // which side changed it (no record of the playlist, or only members
    // the record lacks out of place): Engine takes rekordbox's order,
    // checked, every move under the playlist's order item. Never a
    // conflict (BothChanged on an order is the same write).
    NoBaselineOrder,
    NoBaselineValuesDiffer,  // a rating or a comment, both set and different: conflict
    NoBaselineEngineValue,   // a rating or a comment only Engine has: kept, removing it is unattributed
    NoBaselineCues,          // cues without a record: what SyncPlanner::plan decides (Sync Cue Points)
    // Engine holds a hot cue and a loop on one pad of the track (#516),
    // which rekordbox cannot: Sync Cue Points reads such a loop under the
    // pad it has in rekordbox, which the record's pad by pad merge does not
    // know. A track Sync Cue Points has something to do for is held out
    // here, its record kept, never ticked; the row says to sync its cues
    // there. Nothing to do: no row.
    LoopBesideHotCueHeldOut,
    NoBaselineRenameGuess,   // an Engine-only playlist that looks like this one renamed: conflict
    // An Engine pad sits where rekordbox had a memory cue it no longer
    // has, on a pad Engine DJ's import would not have given it
    // (cuesFromEngine's uncertain list): the translation, to remove, or a
    // hot cue of Engine's own, to keep? Nothing on the stick says.
    EngineMemoryOrHotCue,
    // Refusals and things to fix elsewhere first.
    RekordboxPathShared,  // two or more rekordbox playlists at one path: conflict
    EnginePathAmbiguous,  // enginePlaylistCountAtPath != 1
    DuplicateEngineRows,  // two Engine rows for one file: Clean Up first
    FileNotOnStick,       // rekordbox lists a file the stick does not have
    // Both sides hold a beat grid, or both a waveform, of the track, and
    // they differ (#136): the user picks. Raised beside the plan, not by
    // the planner, from what the stick's analysis holds.
    AnalysisDiffers,
    // The "<name> tracks" playlist Seabass made inside rekordbox's folder
    // for the tracks of Engine's playlist <name> (#361) is gone: deleted,
    // moved out of the folder, or made a folder. A member Engine's
    // playlist still holds is a conflict, kept in Engine unless the DJ
    // takes it out; never a remove of its own.
    TracksChildGone,
    // The stick holds more than one file of nearly this name and does not
    // say which of them rekordbox and Engine mean (#474): a refusal. Also a
    // playlist's add whose one Engine row may be another track's (#488).
    FilesNotTold,
    // rekordbox dropped the recorded file, and Engine's row may be of
    // another one of nearly that name, or the record has two such tracks and
    // the stick not both files: conflict, the row stays unless the DJ takes
    // it out. Or the record had one of two such tracks in a playlist and does
    // not say which (MemberNotKnown): putting it in is offered unticked,
    // taking it out is a conflict.
    RecordedFileUnsure,
    // rekordbox lists a track the DJ deleted from the stick in Seabass, or
    // one that may be it (EngineUpdateInput::deletedBefore): offered
    // unticked.
    DeletedBefore,
    // rekordbox lists a new track, and what the DJ deleted from the stick
    // could not be read (EngineUpdateInput::deletionNotes): offered
    // unticked, since it may be one of those.
    DeletionsUnread,
};

// A track the DJ deleted from the stick, as it was then.
struct DeletedTrack
{
    std::string date;  // the day, "2026-12-25"
    std::string artist;
    std::string title;
    double lengthSeconds = 0.0;  // 0: not known
    std::string stickRelativePath;
};

// Whether the stick says which tracks the DJ deleted (none is an answer).
enum class DeletionNotes
{
    Known,
    Unreadable,    // the file is there, damaged or not readable now
    NewerSeabass,  // a newer Seabass wrote it
};

// What that says of a track rekordbox lists now.
struct DeletedBefore
{
    std::string day;    // "25 December", empty: not known
    bool sure = false;  // the same track; else it only may be
    // Not sure, and found by artist, title and length: the deleted file had
    // another path. rekordbox names folders after tags, which may change.
    bool elsewhere = false;
};

// One cue item a cue row covers (rekordbox_baseline.hpp's cue keys).
struct CueItemState
{
    std::string key;
    std::string rekordboxState;  // engineUpdateStateHash of rekordbox's cue there
};

// What every row carries.
struct EngineUpdateItemHeader
{
    // The item this row is about (rekordbox_baseline.hpp's itemKey
    // grammar). Rows that share a key are one item and are ticked
    // together: a member moved within a playlist is a remove and an add,
    // and a copy swapped for another is the remove that rides with an add.
    // A playlist's order Engine takes from rekordbox without a record
    // that says rekordbox changed it is one item, order:<id>, every move
    // of it a row under that key.
    std::string key;
    bool checkedByDefault = false;
    bool conflict = false;
    EngineUpdateReason reason = EngineUpdateReason::None;
    std::string reasonText;
    // Keys of rows this one cannot be applied without: a new track's
    // membership needs the track, a playlist's membership needs the
    // playlist's create or rename and its parents'. Unticking one of
    // these unticks this row.
    std::vector<std::string> dependsOn;
    // Keys of rows of which one is enough (#236: any row that writes the
    // track to Engine brings its beat grid). Unticking the last of them
    // unticks this row; ticking it with none ticked ticks the first.
    std::vector<std::string> dependsOnOneOf;
    // engineUpdateStateHash of rekordbox's state of the item: what a
    // declined item is recorded with in RekordboxBaseline::declined, and
    // what that record is compared against on the next plan.
    std::string rekordboxState;
    // Only about tracks the DJ deleted (DeletedBefore): such an add, what
    // needs it, and a playlist with nothing else in it. Offered, and
    // nothing that waits to be synced.
    bool forDeletedTrack = false;
    // Unticked for no reason but its track, itself offered unticked
    // (DeletedBefore, DeletionsUnread): a place of it in a playlist, or a
    // playlist holding only such tracks. Ticking the track by hand ticks it.
    bool untickedWithTrack = false;
    // Cue rows only (CueEdit, and a conflict whose key is a cue key):
    // every cue item the row covers, key and rekordboxState above being
    // the first of them. A cue write replaces a track's whole cue set,
    // so one row carries all of a track's cue items that go one way. A
    // declined cue row records each of these in
    // RekordboxBaseline::declined; the row stays out while every one of
    // them is declined at its state, and a declined item is left out of
    // the rows it would have joined.
    std::vector<CueItemState> cueItems;
};

struct TrackToAdd
{
    EngineUpdateItemHeader header;
    Track rekordbox;  // the row to copy; rating, comment and cues (junk left out) ride along
    std::string stickRelativePath;
    std::string pathKey;
};

struct TrackToRemove
{
    EngineUpdateItemHeader header;
    Track engine;
    std::string pathKey;
    int playlistCount = 0;  // how many Engine playlist entries hold it
};

struct PlaylistCreate
{
    EngineUpdateItemHeader header;
    std::uint32_t pdbId = 0;
    std::string path;  // "Folder/List", as rekordbox has it now
    // The titles `path` joins, top level first, when known: a title may
    // hold a "/", so the writer builds the playlist from these, never by
    // cutting `path` (#327). Empty: not known. A stopgap for #324.
    std::vector<std::string> titles;
    bool folder = false;
};

struct PlaylistRename
{
    EngineUpdateItemHeader header;
    std::uint32_t pdbId = 0;
    // Engine's path at apply time: after the renames of its parents that
    // come before it in the proposal (parents first), so a writer applying
    // them in order finds it there.
    std::string fromPath;
    std::string toPath;
    // The titles `toPath` joins, top level first, when known: a title may
    // hold a "/", so the writer finds the new place from these, never by
    // cutting `toPath` (#324). Empty: not known. A stopgap for #324.
    std::vector<std::string> toTitles;
    // As PlaylistDelete::engineId: the writer renames that one and no
    // other at `fromPath` (#324). 0: not known.
    std::int64_t engineId = 0;
    // Its place among this plan's renames, those a conflict's answer makes
    // too: `fromPath` holds in this order only, never in the order the
    // conflicts are listed or answered (#455).
    int turn = 0;
};

struct PlaylistDelete
{
    EngineUpdateItemHeader header;
    std::uint32_t pdbId = 0;
    std::string path;  // Engine's path at apply time, after the renames
    // Engine's path before this save writes anything (#112). A delete
    // does not depend on the renames above it, so the DJ may leave one of
    // them out: the writer then finds the playlist by this path with only
    // the renames it staged before the delete applied to it
    // (pathAfterRenames), never by `path`, which assumes them all.
    std::string pathNow;
    // The ids of the playlist and of the folders above it in the record:
    // only a rename of one of these moves it. A top-level "A/B" is not
    // inside folder A, so A's rename leaves it where it is (#324).
    std::vector<std::uint32_t> movedBy;
    // Engine's Playlist.id of it, which no rename changes: the writer
    // deletes that one and no other at the path (#324). 0: not known.
    std::int64_t engineId = 0;
    bool folder = false;
    int engineMembers = 0;
    // The tracks Engine has in it, by pathKey: a yes to the delete was about
    // these and no others (#651).
    std::vector<std::string> members;
};

// One entry of an Engine playlist. Proposals list a playlist's removes
// before its adds, adds in rekordbox's order.
struct MembershipEdit
{
    enum class Kind { Add, Remove };

    EngineUpdateItemHeader header;
    Kind kind = Kind::Add;
    std::uint32_t pdbId = 0;
    std::string playlistPath;  // Engine's path at apply time: rekordbox's path now
    // Engine's own titles of that playlist as read from its m.db, top level
    // first, so the writer finds it by id (#324). Empty when Engine has no
    // such playlist yet or will only have it after a rename of this sync:
    // never rekordbox's titles, which may spell the path differently.
    std::vector<std::string> engineTitles;
    std::string pathKey;
    // Add: rekordbox's row (Engine's may not exist yet; the writer finds
    // it by file at apply time). Remove: Engine's row.
    Track track;
    // Add only: the member to insert after, by pathKey; empty for the
    // start of the playlist. The member before this one in rekordbox's
    // playlist that Engine holds or that an earlier add of this proposal
    // puts there. When that earlier add stays out, its own place counts
    // (PlacesLeftOut).
    std::string afterPathKey;
    // A move of the playlist's order (order:<id>) only: a hash of the whole
    // order on both sides. The same moves may come of other orders, and a
    // tick was for these (#651).
    std::string bothOrders;
};

// The adds that stay out of their playlists (unticked, or left out at an
// earlier sync), each with the member it would have gone after: what goes
// after one of them goes after that instead, back to one Engine has or gets,
// or first. Without it the track would go last, and rekordbox's order be
// recorded as Engine's.
class PlacesLeftOut
{
public:
    void leaveOut(const MembershipEdit &add);
    // A copy of the track that Engine's playlist keeps, or gets: a move
    // left out leaves it where it is.
    void keep(const MembershipEdit &edit);
    std::string placeAfter(const MembershipEdit &add) const;

private:
    using Member = std::pair<std::string, std::string>;  // playlist path, path key
    std::map<Member, std::string> m_after;
    std::set<Member> m_kept;
};

// `adds`, each a path key and the one it goes after, by their numbers: each
// after the one it names, and otherwise as given. An answer's moves and the
// tracks rekordbox added beside them come from two rows, and one written
// before the track it goes after would go last.
std::vector<std::size_t> inOrderOfPlaces(const std::vector<std::pair<std::string, std::string>> &adds);

// A rating, a comment or a genre, either direction. Toward rekordbox only
// as a restore (ExportDropped), and only ratings: export.pdb has no room
// for comments, and Sync writes genres onto Engine alone (#368, Q5).
struct MetadataEdit
{
    enum class Field { Rating, Comment, Genre };
    enum class Direction { ToEngine, ToRekordbox };

    EngineUpdateItemHeader header;
    Field field = Field::Rating;
    Direction direction = Direction::ToEngine;
    Track rekordbox;
    Track engine;
    std::string pathKey;
    std::optional<int> rating;  // the value to write, nullopt clears it
    std::string comment;
    // Field::Genre: rekordbox's genre as it spells it, "" clears Engine's.
    std::string genre;
    // ToRekordbox only: true when this puts back a value the baseline
    // records Seabass wrote (EngineUpdateReason::ExportDropped), false
    // when it is Engine's value written over rekordbox's, which nothing
    // says Seabass wrote (an OriginUnknown conflict's Engine choice). A
    // description must not claim Seabass wrote what it only copies.
    bool restoresSeabassWrite = false;
    // Non-empty: the answer to remember when this edit is saved, as the
    // record's declined entry under header.key (keptRatingAnswer). A
    // rating Seabass wrote and rekordbox's export keeps bringing back
    // otherwise: kept as Engine's once, it goes back by itself after each
    // such export, until rekordbox's rating is another again.
    std::string rememberAs;
};

// The declined entry that remembers "Engine's rating kept over
// rekordbox's" for a rating item: Engine's stars, and rekordbox's state
// when it was answered. Never equal to a state, so the planner's
// declines never take it for a decline; a Seabass build without it
// asks again, as it always did.
std::string keptRatingAnswer(std::optional<int> engineStars, const std::string &rekordboxState);

// One track's cues, either direction, as a SyncPlan that SyncPlanChange
// writes unchanged: plan.match is {rekordbox, Engine}, so ToB writes
// Engine and ToA writes rekordbox, and cuesToApply is the track's whole
// new cue set on that side (Engine's in Engine's terms, colours kept).
//
// With a baseline, a track has at most one CueEdit per direction and at
// most one cue conflict. Every choice of that conflict is computed from
// the same Engine and rekordbox sets as the track's CueEdits and already
// contains their changes (the conflict dependsOn their keys), so a writer
// stages a conflict's chosen CueEdit after the track's CueEdits, never
// instead of an earlier one, and the last write is the complete one.
struct CueEdit
{
    EngineUpdateItemHeader header;
    SyncPlan plan;
    std::string pathKey;
    // This write puts Engine's cue over a 0:00 cue on rekordbox (one of
    // startCuesOverEngine, "Ignore cues at 0:00" on), whatever the header's
    // reason says: a restore riding with it carries ExportDropped. The
    // export page's note counts the rows with this set, one per track.
    bool startCueOverEngine = false;
};

// rekordbox's beat grid or waveform of a track onto Engine's row, over
// Engine's own: only ever a conflict's choice (AnalysisDiffers), never a
// row of the plan. Keyed "analysis:grid:<pathKey>" or
// "analysis:waveform:<pathKey>", outside the record's grammar
// (parseItemKey gives nullopt), so the record never holds it: the
// analysis itself says, next time, whether the two still differ.
struct AnalysisEdit
{
    enum class Part { Grid, Waveform };

    EngineUpdateItemHeader header;
    Part part = Part::Grid;
    Track rekordbox;
    Track engine;
    std::string pathKey;
    // A row whose flag is down over the player's own waveform takes
    // rekordbox's only as a completion: the answer then writes rekordbox's
    // whole analysis (grid and waveform), as Beat Grids & Waveforms does.
    bool completesRow = false;
    // The grid was locked on the player when the conflict was raised: the
    // answer then writes over the lock, as the user saw it. A lock set
    // since is the DJ's newer word, and stays.
    bool engineLocked = false;
    // What the conflict showed of rekordbox's analysis of the part (both
    // parts for a completion): the write leaves the track alone when it
    // changed since.
    std::string analysisDigest;
};

std::string analysisItemKey(AnalysisEdit::Part part, const std::string &pathKey);

// genreItemKey(pathKey), a track's genre (#368): rekordbox_baseline.hpp.
// The ONE question about every track whose genres differ and whose genre
// nothing recorded (the first Sync, a track new to the record, a genre
// Engine lacks where both had one, as a new Engine library beside an old
// record does): "genres:unrecorded". Declined, it stays out while the same
// tracks differ in the same way.
inline constexpr const char *UnrecordedGenresItemKey = "genres:unrecorded";
// Either of the two above. A genre question answered with Engine's side
// writes nothing, and the record keeps no genre of it: it is remembered
// as declined, with its state, and asked again once that changes.
bool isGenreItemKey(const std::string &key);

// #236: a rekordbox Export replaced Seabass's own analysis of the track
// (the analysis ledger's grid is no longer in its analysis file), and the
// Engine's beat grid is still the one Seabass left there. Engine's cues
// were set against that grid: ticked, rekordbox's grid goes over it, and
// each cue on a beat of it moves to the same beat of rekordbox's grid, in
// the same save, the move recorded first (#192). Unticked, neither is
// written, and the grid is a question (AnalysisEdit) the next time.
struct CueGridMoveEdit
{
    EngineUpdateItemHeader header;
    Track rekordbox;
    Track engine;
    std::string pathKey;
    // The largest move and how many cues move, as the page shows them.
    double largestMoveMs = 0.0;
    int cuesMoving = 0;
    // The cues that stay where the grid beside them moves.
    int cuesStaying = 0;
    // Engine's grid the row was planned from, as a fingerprint.
    std::string engineGrid;
};

std::string cueGridMoveItemKey(const std::string &pathKey);

// One of rekordbox's My Tags, or a category of them, as a playlist or folder
// in Engine (#369, domain/engine_tag_planning.hpp): one row a tag, however
// many tracks come and go.
struct TagMember
{
    std::string filePath;  // Engine's row's file, or rekordbox's where Engine has none yet
    std::string title;
    std::string pathKey;
    bool newInEngine = false;  // only with the track's own add
    std::int64_t place = 0;    // in rekordbox's collection
};
struct TagEdit
{
    EngineUpdateItemHeader header;
    // A category's folder, renamed, with every tag in it; `tag` has no name.
    bool category = false;
    MyTagName tag;  // as rekordbox has it now, or had it when `deletes`
    std::optional<MyTagName> renamedFrom;  // its name in Engine
    bool make = false;     // Engine has no playlist for it yet
    bool deletes = false;  // rekordbox no longer has it
    int tracksInEngine = 0;  // of one to delete
    std::vector<std::int64_t> engineIds;  // those tracks, by Engine's Track.id
    std::vector<TagMember> add;
    std::vector<TagMember> remove;
    // The whole folder made again after the player lost it: each tag in it, as
    // a row of its own would have it. `tag` is empty then.
    std::vector<TagEdit> folderOf;
};
struct TagPlanInput;

// Any one write of the proposal, for a conflict's choices.
using EngineUpdateEdit = std::variant<TrackToAdd, TrackToRemove, PlaylistCreate, PlaylistRename, PlaylistDelete,
                                      MembershipEdit, MetadataEdit, CueEdit, AnalysisEdit, CueGridMoveEdit, TagEdit>;

// Something the planner cannot decide. Each choice is what staging it
// writes; an empty choice writes nothing (Engine keeps what it has).
// Both empty: nothing here can resolve it (two Engine rows for one file,
// an ambiguous Engine path), the reason says what to do instead.
struct EngineUpdateConflict
{
    EngineUpdateItemHeader header;
    std::string pathKey;  // for a track's items; empty for a playlist's
    // The two buttons, each what its choice does, in a DJ's words ("Remove
    // it from Engine", "Keep it in Engine"); both empty for a refusal.
    std::string rekordboxSide;
    std::string engineSide;
    std::vector<EngineUpdateEdit> rekordboxChoice;
    std::vector<EngineUpdateEdit> engineChoice;
    // Items the record keeps as they were while the conflict is open, and
    // only then: an answer that writes something settles them with its
    // own key, so a save of it advances them with the rest of rekordbox
    // (a reused id's members and order, #125, whose answer rows all carry
    // the playlist's key). A save that stops before that answer lands puts
    // them back too (RekordboxExportSyncController::stageSelected).
    std::vector<std::string> heldWhileOpen;
    // Items the answer does not settle and no record can place, so they are
    // asked after it (askedWithoutRecord): another order in a playlist that
    // was renamed.
    std::vector<std::string> askedAfter;
    // Engine's side is a decline of rekordbox's state, as Leave Out is, not
    // an item both have now: rekordbox still has what was there before
    // Seabass changed it (#562), and the record keeps Seabass's.
    bool keepDeclines = false;
};

// Shown, never written.
struct EngineOwnItem
{
    EngineUpdateItemHeader header;
    Track engine;              // the track's items
    std::string playlistPath;  // the playlist's items
    // A playlist (or folder) only Engine has, no rekordbox playlist
    // accounting for it, and the tracks it holds: listed on its own, it
    // is not a change of Engine's to anything rekordbox has.
    bool engineOnlyPlaylist = false;
    bool folder = false;
    int trackCount = 0;
};

struct EngineUpdateProposal
{
    bool hasBaseline = false;
    bool authorUnknown = false;  // the record's own (RekordboxBaseline::authorUnknown)
    DeletionNotes deletionNotes = DeletionNotes::Known;  // EngineUpdateInput's own
    std::uint64_t baselineSequence = 0;
    std::uint64_t currentSequence = 0;

    // In the staging order of the plan's "Writers": creates (parents
    // first), adds, renames (parents first), memberships, metadata, cues
    // to Engine, deletes (deepest first), removals, restores.
    std::vector<PlaylistCreate> playlistsToCreate;
    std::vector<TrackToAdd> tracksToAdd;
    std::vector<PlaylistRename> playlistsToRename;
    std::vector<MembershipEdit> membership;
    std::vector<MetadataEdit> metadataToEngine;
    std::vector<CueEdit> cuesToEngine;
    // #236: Engine's cues onto rekordbox's grid, which replaces Seabass's.
    std::vector<CueGridMoveEdit> cueMovesToEngine;
    std::vector<PlaylistDelete> playlistsToDelete;
    std::vector<TrackToRemove> tracksToRemove;
    std::vector<MetadataEdit> restoresToRekordbox;
    // Restores, Engine's cues over rekordbox's 0:00 ones and its empty
    // pads, and the fallback's writes onto rekordbox.
    std::vector<CueEdit> cuesToRekordbox;
    // rekordbox's My Tags (#369), after the tracks to add and before the
    // playlists to create.
    std::vector<TagEdit> tags;

    std::vector<EngineUpdateConflict> conflicts;
    std::vector<EngineOwnItem> engineOwnKept;
    // Adds refused because the file is not on the stick (FileNotOnStick),
    // never checked, said so.
    std::vector<TrackToAdd> notAdded;
    // Keys left out because the user declined them and rekordbox has not
    // changed them since, or because a row they depend on was left out.
    // Also the member and order items of a recorded playlist moved into
    // a refused new folder (#124), what is in a playlist or a file that a
    // refusal names, and the members no row can put into Engine or take
    // out of it (#457): the record keeps them as they were. A
    // conflict that holds items only while it is open lists them as its
    // own (EngineUpdateConflict::heldWhileOpen), not here.
    std::vector<std::string> declinedSuppressed;
    // Cue keys whose Seabass mark (#560) both libraries settled: each
    // holds the cue the mark says rekordbox had there. The record drops
    // the marks (dropSettledCueMarks).
    std::vector<std::string> cueMarksSettled;
    // The items the record has as left open (#570, leftOpenKey) that both
    // libraries agree on by now: the record drops their marks
    // (settleLeftOpen). None while a track entry is left out (#508).
    std::vector<std::string> leftOpenSettled;
    // The playlists Seabass renamed (#562) that Engine has under rekordbox's
    // name again, by their keys: one name in both, so the save counts them
    // as applied.
    std::vector<std::string> namedBack;
    // The items of the rows left out ("Leave Out", #570) that rekordbox has
    // not changed since: a row by its key, a cue by its own. Not what went
    // with one, nor a question answered with Engine's side.
    std::vector<std::string> keptOut;
    // How many of those the user declined; the others are held with a
    // refusal, and nobody declined them.
    std::size_t declinedBefore = 0;

    // Nothing to write and nothing to decide. Engine's own, the refusals
    // and the suppressed keys are information and do not count.
    bool empty() const;
    // Something to write or decide, and all of it cues: the page links to
    // Sync Cue Points.
    bool onlyCues() const;
};

// What `proposal` asks, or offers, only because no record says which side
// changed it, and a record as rekordbox has it would settle for good: left
// open, the record marks it (settleLeftOpen, #570).
std::set<std::string> askedWithoutRecord(const EngineUpdateProposal &proposal);

// How many rows EngineUpdateProposal::keptOut comes to: a track's cues are
// one.
int keptOutCount(const std::vector<std::string> &keys);

// `record` as if nobody had left `keys` out: a plan against it offers them
// again. An order is marked as left open, or it would read as Engine's own.
RekordboxBaseline offeringAgain(RekordboxBaseline record, const std::vector<std::string> &keys);

// A paired tracks child renamed in rekordbox, as foldTracksChildren()
// found it.
struct RenamedTracksPlaylist
{
    PlaylistTracksChild pair;
    std::string folderPath;
    std::string folderName;
    std::string childPath;
    std::string childName;
    bool folded = false;  // its tracks are the folder's now
    // The record has the folder as Engine's playlist, so the ids are the
    // pairing's: only what the child holds can still say otherwise.
    bool recorded = false;
    // The child still has the name Seabass gave it, for the folder's name in
    // the record or Engine's when paired: only the folder was renamed (#455).
    bool nameKept = false;
};

// One Engine playlist or folder as the stick has it.
struct EnginePlaylistInfo
{
    std::string path;  // "Folder/List", as the Engine reader spells it
    bool folder = false;
    // enginePlaylistCountAtPath(path): more than one is ambiguous and
    // nothing at that path is edited.
    int countAtPath = 1;
    // The titles of the node and of every folder above it, top level
    // first: `path` is them joined with "/", but a title may itself hold
    // a "/", so `path` cannot be cut back into them (#327, #328). A stopgap
    // for #324's playlist path type.
    std::vector<std::string> titles;
    // Playlist.id: what PlaylistMembership::playlistId carries for the
    // tracks this node holds, so a scan can tell two nodes that spell one
    // path apart (#324).
    std::int64_t id = 0;
    // Whether the node has children, Engine's own notion of a folder. Kept
    // beside `folder` because a folder Seabass made reads back as an empty
    // playlist: its side store's mark (engineMarkedFolderIds) says folder,
    // where no child does yet (#360).
    bool hasChildren = false;
    // One of rekordbox's My Tags (#369, domain::tagListsToHide()): not a
    // playlist of the DJ's, so nothing that plans, compares or exports
    // playlists takes it. A track's memberships never name one.
    bool myTags = false;
};

struct EngineUpdateInput
{
    std::vector<Track> rekordbox;  // export.pdb's tracks with playlists and positions
    std::vector<Track> engine;     // rows with streamingSource are ignored
    std::vector<PlaylistInfo> rekordboxPlaylists;
    std::vector<EnginePlaylistInfo> enginePlaylists;
    std::optional<RekordboxBaseline> baseline;  // nullopt: the fallback for everything
    std::uint64_t currentSequence = 0;          // export.pdb's sequence now
    // Engine's Track.pdbImportKey by Engine sourceId. A row missing here is
    // treated as imported (not 0): unsure means conflict.
    std::map<std::string, std::int64_t> enginePdbImportKey;
    // As for baselineFrom: Track::filePath to the stick-relative path, and
    // that to the comparison key. Unset means identity.
    std::function<std::string(const std::string &)> stickRelativeOf;
    std::function<std::string(const std::string &)> pathKeyOf;
    // Whether the stick has the file at this stick-relative path. Unset
    // means it does.
    std::function<bool(const std::string &)> fileExists;
    // For the pairing: within one stick, a rekordbox row meets its own
    // file's Engine row, never a twin copy's with the same tags (#307,
    // #337). Unset means paths and tags only.
    const StickFiles *stickFiles = nullptr;
    // The pairs foldTracksChildren could not fold, their child gone from
    // its folder (#361): the planner asks about each member Engine's
    // playlist would lose, instead of planning the remove.
    std::vector<PlaylistTracksChild> tracksChildrenGone;
    // The pairs that were folded (#421): Engine's playlist of one may be in
    // another folder than rekordbox's. Without a record that says so the
    // planner refuses it, and never creates it a second time.
    std::vector<PlaylistTracksChild> tracksChildren;
    // The children foldTracksChildren found renamed (#445): the planner
    // folds on, or refuses the folder.
    std::vector<RenamedTracksPlaylist> tracksChildrenRenamed;
    // Path keys whose rows may be of more than one file of the stick, and
    // those whose recorded track may have been another file than Engine's
    // (#474; application::StickTrackKeys finds both): asked about, never
    // planned.
    std::set<std::string> unsureKeys;
    std::set<std::string> recordUnsureKeys;
    // Those two tracks only by the record, one of their files gone: what
    // rekordbox no longer lists of them is asked about too. Each with the
    // key that they share.
    std::map<std::string, std::string> recordedApartKeys;
    // The genres the record's companion counts for this record (#368),
    // by (pathKey, exact stick-relative path) as it keys them; "" is a
    // genre recorded as none. A track not here, or everything when
    // `genresRecorded` is false, is not recorded.
    bool genresRecorded = false;
    std::map<std::pair<std::string, std::string>, std::string> recordedGenres;
    // When two genres are one (application::foldedGenre: case and outer
    // blanks do not count, #368 Q2): the planner compares the folded
    // texts. Unset means exact spelling.
    std::function<std::string(std::string_view)> foldGenre;
    // Keys under which one library lists two tracks of almost one name, one
    // of them without its file (#488; application::keysOfTwoTracks()):
    // Engine's one row there goes into a playlist of rekordbox's only where
    // it is spelled as each of rekordbox's rows of the key in that playlist.
    // Otherwise the add is refused, with the reason (FilesNotTold). And
    // Engine's one row is paired with rekordbox's row spelled as it (#490);
    // with none so spelled, nothing is planned for the key, and a
    // FilesNotTold row says why.
    std::set<std::string> twoTracksKeys;
    // Of those, the keys that count only because the stick's OneLibrary
    // could not be read (#488 round 4, S3): their rows say that, not that
    // the stick lists two tracks.
    std::set<std::string> oneLibraryUnreadKeys;
    // The tracks rekordbox lists that the DJ deleted from the stick, or
    // may have, by exact stick-relative path. An add of one is unticked,
    // and so is what needs it.
    std::map<std::string, DeletedBefore> deletedBefore;
    // Not Known: what the DJ deleted could not be read, and every add is
    // unticked.
    DeletionNotes deletionNotes = DeletionNotes::Known;
    // Track entries of export.pdb the read had to leave out (#508,
    // domain::CatalogDamage::tracksLeftOut): any of Engine's tracks may be
    // one of them, so none counts as removed in rekordbox.
    std::size_t rekordboxTracksLeftOut = 0;
    // And more of them, nobody knows how many (#568,
    // domain::CatalogDamage::tracksUncounted).
    bool rekordboxTracksUncounted = false;
    bool rekordboxTracksMissing() const { return rekordboxTracksLeftOut > 0 || rekordboxTracksUncounted; }
    // The My Tags of both sides (#369); null on a stick that has none.
    std::shared_ptr<const TagPlanInput> tags;
};

// #361: Engine's playlist that holds tracks and playlists at once is a
// folder on the Pioneer side, its tracks in a child "<name> tracks"
// (playlist-tracks-children.tsv pairs them). Sync reads that child back
// as the folder's own tracks, so Engine's ONE playlist gets them and no
// "<name>/<name> tracks" is ever planned. For each "rekordbox" pair whose
// child is still a playlist directly inside its folder: the child's
// memberships move to the folder (positions kept), the child node goes,
// and the folder becomes a playlist; a rename of the child keeps it
// paired. The baseline, when given, is folded the same way, declines of
// the child's members and order moved to the folder's id, so a record
// made before the fold reads as one made after it.
// Returns the pairs whose folder is still there and whose child is not
// (deleted, moved out, or now a folder): EngineUpdateInput's
// tracksChildrenGone. Their folder reads as an empty playlist where the
// baseline records it as one, so nothing turns it into a folder in
// Engine. A pair whose folder id is gone or names a playlist is stale
// and left out: whatever is at that id is planned as it is. So is a
// pair whose ids now name another folder's playlists (export.pdb reuses
// the ids of deleted playlists, a re-export may number them anew):
// tracksChildFits() tells them, for the record as for the stick. Where the
// record has the folder as Engine's playlist the ids are the pairing's,
// whatever the folder and the child are called now (#455).
// A child under another name than Seabass gave it goes into `renamed`: only
// Engine's playlists, or the tracks the baseline has for the folder, tell
// whether it is still that child (#445). One the baseline knows under
// another name as well is a playlist of its own: it is not folded, on the
// stick nor in the baseline.
std::vector<PlaylistTracksChild> foldTracksChildren(std::vector<Track> &rekordbox,
                                                    std::vector<PlaylistInfo> &playlists,
                                                    RekordboxBaseline *baseline,
                                                    const std::vector<PlaylistTracksChild> &pairs,
                                                    std::vector<RenamedTracksPlaylist> *renamed = nullptr);

class EngineUpdatePlanner
{
public:
    static EngineUpdateProposal plan(const EngineUpdateInput &input);
};

// The hash recorded for a declined item (FNV-1a 64, 16 hex digits) of a
// canonical spelling of rekordbox's state of it. Stable across runs and
// builds, unlike std::hash.
std::string engineUpdateStateHash(std::string_view canonicalState);
// The canonical spelling of a cue item: what rekordbox holds on a pad, or
// its memory cue at a place (nullptr: none).
std::string cuePadState(int pad, const std::vector<CuePoint> &cues);
std::string cueMemoryState(const CuePoint *cue);

// One rename of a save, in its order: the id it renames, from, to.
struct RenameStep
{
    std::uint32_t pdbId = 0;
    std::string fromPath;
    std::string toPath;
};

// `path` where Engine has it after `renames`, applied in their order: only
// the renames of an id in `movedBy` (the playlist's own and its folders',
// PlaylistDelete::movedBy) move it. A title may hold a "/", so a rename
// whose from-path merely starts the path is no reason (#324).
std::string pathAfterRenames(std::string path, const std::vector<RenameStep> &renames,
                             const std::vector<std::uint32_t> &movedBy);

}  // namespace seabass::domain
