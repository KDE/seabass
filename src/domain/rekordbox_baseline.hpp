// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

// How the rekordbox side of a stick looked at the last point Seabass knew
// it level with Engine: the B of Sync after Rekordbox Export's three-way
// merge (docs/sync-after-rekordbox-export-plan.md).
//
// Neither catalog records who changed what. export.pdb's sequence moves
// on every write, Engine's pdbImportKey says only "came from an import",
// and no clock decides a sync. So Seabass keeps its own record and plans
// per item: where R differs from B and E still equals B, rekordbox
// changed it. Types and baselineFrom only; reading and writing the file
// is infrastructure's.

// Who put a cue or a rating on the rekordbox side. Seabass knows its own
// writes (a sync from Engine, the cue editor); a rekordbox export
// regenerates the analysis files from master.db and drops them. Rekordbox
// means the export wrote it; Unknown is everything nobody recorded,
// including all of a baseline built from a read, and the planner turns
// Unknown into a conflict rather than a guess.
enum class ValueOrigin { Rekordbox, Seabass, Unknown };

struct BaselineCue
{
    CuePoint cue;
    ValueOrigin origin = ValueOrigin::Unknown;
};

// One export.pdb track. pathKey is what the three sides are paired on:
// the stick-relative path through the caller's normalizedPathKey, so it
// survives the stick mounting somewhere else.
struct BaselineTrack
{
    std::string pathKey;
    std::string stickRelativePath;
    // export.pdb's analyze_path as the catalog spells it: where the
    // player takes the cues from, and what a restore writes.
    std::string analysisFile;
    std::uint32_t pdbId = 0;  // 0 when the row's sourceId is not a number
    std::optional<int> rating;  // 0 to 5 stars, nullopt when unrated
    ValueOrigin ratingOrigin = ValueOrigin::Unknown;
    std::string comment;
    double bpm = 0.0;
    std::int64_t durationMs = 0;
    std::vector<BaselineCue> cues;
    // Who made the row in export.pdb, by its master ids (#559): Rekordbox
    // with both, Seabass with neither, Mixed with one, Unknown where they
    // were not read. Only of a baseline built from a read: the record's file
    // keeps no such field, and a row read from it is Unknown.
    enum class Maker { Unknown, Rekordbox, Seabass, Mixed };
    Maker maker = Maker::Unknown;
};

// One export.pdb playlist or folder. The id, not the path, says which
// playlist it is: a rename keeps the id and changes the path, and an
// empty playlist is here although no track names it.
struct BaselinePlaylist
{
    std::uint32_t id = 0;
    std::uint32_t parentId = 0;  // 0 at the top level, as export.pdb has it
    bool folder = false;
    std::string path;  // "Folder/List", spelled as PlaylistMembership::name
    // Ordered member pathKeys; a track listed twice is two entries.
    // Always empty for a folder.
    std::vector<std::string> members;
};

// RekordboxBaseline's index of its tracks by pathKey: every row of a key,
// in reader order. Built on the first lookup and again whenever the rows
// it was built over are no longer the rows there: another buffer or
// another count of rows, or a hit whose row no longer carries its key.
// What that cannot see, a row's pathKey changed in place or rows replaced
// without their count changing, the code that does it says with
// invalidate(). A copy or a move starts with no index of its own.
// Lookups are safe from several threads at once.
class BaselineTrackIndex
{
public:
    BaselineTrackIndex() = default;
    BaselineTrackIndex(const BaselineTrackIndex &) noexcept {}
    BaselineTrackIndex(BaselineTrackIndex &&) noexcept {}
    BaselineTrackIndex &operator=(const BaselineTrackIndex &) noexcept
    {
        invalidate();
        return *this;
    }
    BaselineTrackIndex &operator=(BaselineTrackIndex &&) noexcept
    {
        invalidate();
        return *this;
    }

    // The indexes into `tracks` of every row whose pathKey is `pathKey`,
    // in order; empty when none. Valid until `tracks` changes.
    const std::vector<std::size_t> &rowsOf(const std::vector<BaselineTrack> &tracks,
                                           const std::string &pathKey) const;
    void invalidate() const noexcept;

private:
    void buildLocked(const std::vector<BaselineTrack> &tracks) const;

    mutable std::mutex m_mutex;
    mutable bool m_built = false;
    mutable const BaselineTrack *m_data = nullptr;
    mutable std::size_t m_size = 0;
    mutable std::unordered_map<std::string, std::vector<std::size_t>> m_rows;
};

struct RekordboxBaseline
{
    // export.pdb's header sequence when this was recorded. A baseline
    // whose sequence equals the stick's is current: rekordbox has not
    // exported since.
    std::uint64_t pdbSequence = 0;
    // Engine's Information.uuid, so a baseline is not read against a
    // different Engine library on the same stick. Filled by the writer.
    std::string engineUuid;
    std::int64_t recordedAtUnix = 0;  // for the reader of the file; decides nothing of a plan
    std::string writer;               // the Seabass version that wrote it, same
    // Seabass saved to the stick without recording what it changed, or may
    // have: a Seabass from before #457 wrote the record or saved after it.
    // What differs from the record on rekordbox's side is then rekordbox's
    // or Seabass's own, and the planner asks before it takes anything out
    // of Engine or renames it there.
    bool authorUnknown = false;
    // Whether the record marks what Seabass adds (#559, seabassMarkKey):
    // every track, playlist and playlist entry Seabass put there has a
    // seabass: mark, and every one whose maker could not be told is on the
    // seabass-unknown: list. Without it, which of the record's items are
    // Seabass's own is not known, and the planner asks before it takes any
    // of them out of Engine.
    bool marksOwnAdditions = false;
    std::vector<BaselineTrack> tracks;
    std::vector<BaselinePlaylist> playlists;
    // Items the user declined, by itemKey, each with a hash of rekordbox's
    // state of that item when it was declined. The page stays quiet about
    // the item until rekordbox changes it again and the hash differs.
    std::map<std::string, std::string> declined;

    // The tracks by pathKey (BaselineTrackIndex): changing a row's
    // pathKey in place, or replacing rows without changing their count,
    // is followed by trackIndex.invalidate().
    BaselineTrackIndex trackIndex;

    // nullptr when absent. Two rows for one file are both kept in tracks,
    // in reader order, and findTrack gives the first: the planner has to
    // see the duplicate, not have it folded away. findTrack goes through
    // trackIndex; the playlist lookups are linear.
    const BaselineTrack *findTrack(const std::string &pathKey) const;
    // The indexes into tracks of every row of `pathKey`, in order.
    const std::vector<std::size_t> &trackRowsOf(const std::string &pathKey) const;
    const BaselinePlaylist *findPlaylist(std::uint32_t id) const;
    const BaselinePlaylist *findPlaylistByPath(const std::string &path) const;
};

// The declined entry of a membership the record does not know: of this
// track or of another of nearly its name (rekeyed). It stays in the record
// until the membership is applied, declined or the same everywhere. Never
// equal to a state hash, so it is not taken for a decline.
inline constexpr const char *MemberNotKnown = "not known";

// The declined entry of an item that was declined with rekordbox's `state`
// (its hash), for this track or for another of nearly its name: it is offered
// again, unticked. Never equal to a state hash.
std::string declinedForEither(const std::string &state);

// `record` with each track under the key `pathKeyOf` gives its
// stickRelativePath, and its playlists' members and its declines with it
// (#474): two files whose paths once shared a key have one each. Where one
// old key becomes several, a member and a decline under it could be any of
// them and are left out: the record then does not know, and nothing is
// removed on its word. Each of them gets a declined entry instead:
// MemberNotKnown for a membership, declinedForEither() for a decline of the
// track or of a value of it. A comment Seabass wrote stays marked for each,
// as the marker names the text. A row without a path keeps its key.
RekordboxBaseline rekeyed(RekordboxBaseline record,
                          const std::function<std::string(const std::string &)> &pathKeyOf);

// Who put an item into the record (#559). A track, playlist or playlist entry
// Seabass added to the stick and rekordbox's export does not have is not
// rekordbox's removal, and a Sync that took it out of Engine would undo
// Seabass's own work. The record says it with declined entries outside the
// itemKey grammar, which Seabass 1.0's reader takes as any other declined
// entry and its planner never takes for a decline:
//
//   seabass:<itemKey>             "added": Seabass put the item there
//   seabass-unknown:track:<key>   "unknown": nothing says who put it there
//   seabass-unknown:playlist:<id> the playlist and the entries of it nothing
//                                 says the maker of, one line for them all:
//                                 "playlist" when the playlist is one of them,
//                                 else "entries", then each entry's pathKey,
//                                 one a line ('\n' never is in a path on a
//                                 FAT or exFAT stick)
//
// Only for track:, playlist: and member: keys. What is neither marked nor on
// the list is rekordbox's, in a record with marksOwnAdditions.
enum class ItemOrigin { Rekordbox, Seabass, Unknown };
inline constexpr const char *SeabassAddedMark = "added";
std::string seabassMarkKey(const std::string &itemKey);
// What the record says of the item. Rekordbox for anything else than a
// track:, playlist: or member: key.
ItemOrigin itemOrigin(const RekordboxBaseline &record, const std::string &itemKey);
// Puts the item down as `origin`, out of the other kind of entry.
void setItemOrigin(RekordboxBaseline &record, const std::string &itemKey, ItemOrigin origin);
// setItemOrigin for many items, in order (a later one for a key wins), each
// playlist's seabass-unknown line read and written once: one call for a
// whole playlist's entries, not one an entry, which reads the line each.
void setItemOrigins(RekordboxBaseline &record, const std::vector<std::pair<std::string, ItemOrigin>> &origins);
// itemOrigin for many items of one record, each playlist's seabass-unknown
// line read once. `record` must outlive it and not change while it is used.
class ItemOrigins
{
public:
    explicit ItemOrigins(const RekordboxBaseline &record)
        : m_record(record)
    {
    }
    ItemOrigin of(const std::string &itemKey) const;

private:
    struct Line
    {
        bool playlist = false;
        std::unordered_set<std::string> entries;
    };
    const Line &lineOf(std::uint32_t playlistId) const;

    const RekordboxBaseline &m_record;
    mutable std::map<std::uint32_t, Line> m_lines;
};
// Whether a declined entry's key is one of these, which are no answer.
bool isItemOriginKey(const std::string &key);

// What a Sync left open that no record decides (#570): a question asked
// because nothing recorded says which side changed the item, and an order the
// record does not know. Recorded as rekordbox has it, the item would read as
// Engine's own change from then on; the mark says that nobody decided, so the
// planner offers it as on a stick without a record until it is answered or
// both libraries agree. A declined entry outside the itemKey grammar, as the
// seabass: marks are: "open:<itemKey>" with the text "asked". Seabass 1.0
// reads it as any other declined entry, never takes it for a decline, and
// drops it at its next Sync.
inline constexpr const char *LeftOpenMark = "asked";
std::string leftOpenKey(const std::string &itemKey);
// The item the mark under `key` is about; nullopt for any other entry.
std::optional<std::string> leftOpenItem(const std::string &key);
bool isLeftOpen(const RekordboxBaseline &record, const std::string &itemKey);
void markLeftOpen(RekordboxBaseline &record, const std::string &itemKey);
// The marks of a Sync's record, after nextBaseline: `asked` (the proposal's,
// askedWithoutRecord) and those `previous` has, without what this save
// applies or declines and without what both libraries agree on by now
// (`settled`, EngineUpdateProposal::leftOpenSettled).
void settleLeftOpen(RekordboxBaseline &next, const RekordboxBaseline *previous, const std::set<std::string> &asked,
                    const std::set<std::string> &applied, const std::map<std::string, std::string> &declined,
                    const std::vector<std::string> &settled);

// The origins of a Sync's record (#559), right after nextBaseline made
// `next` from rekordbox now and kept what the save leaves as it was. The
// record then has marksOwnAdditions. An item `next` has:
// - and `previous` has too: what previous says of it, where previous has
//   marksOwnAdditions and can say it. Where it cannot (a record of a build
//   before #559, or authorUnknown), a track goes by its row's maker, and a
//   playlist or an entry onto the seabass-unknown list: the one-time list of
//   what nothing says the maker of. A track whose rows now have Seabass's
//   ids, or mixed ones, is Seabass's or Unknown whatever previous says: a
//   Seabass save put it back after an export dropped it.
// - and `previous` lacks: a track by its row's maker, Unknown when its rows
//   disagree; a playlist or an entry rekordbox's when this save writes it
//   to Engine (`applied`), else Unknown: Engine had it already, and Seabass
//   may have put it into both. A playlist under an id `offered` names in a
//   reused: key (#99) is another than previous's of the id, so new; only
//   its create, applied, brings its entries along. A rename applied
//   brings, of the entries new to the record, those Engine's playlist at
//   the recorded path lacked before the save (`engineMembers`, Engine's
//   playlists by path to the keys of their tracks); without it, none.
// Nothing is kept for an item `next` lacks.
void settleItemOrigins(RekordboxBaseline &next, const RekordboxBaseline *previous,
                       const std::set<std::string> &applied, const std::set<std::string> &offered,
                       const std::map<std::string, std::set<std::string>> *engineMembers);

// The cues rekordbox held where Seabass wrote over them (#560), so the
// planner knows an export that brings them back from rekordbox's own
// collection from a change made in rekordbox. Under
// seabassMarkKey(cueItemKey(pathKey, cue)) of a hot cue's pad, or of a
// memory cue or loop Seabass took out, the text "replaced" and each cue
// rekordbox had there: " <ms>" for a cue, " <ms>-<end ms>" for a loop.
// Written by recordSeabassWrites before it records the write: a mark
// already there is kept, so rekordbox's cue of before two edits in a row
// is the one remembered, and goes once Seabass writes that cue back
// itself. settleItemOrigins carries the marks into the next record, except
// for a cue whose row the save applied, where the DJ took a side and
// recordSeabassWrites marks anew whatever the save wrote over.
std::string replacedCuesText(const std::vector<CuePoint> &cues);
// What the mark of the cue at `cueItemKeyText` says rekordbox had there,
// nullopt without a mark (or one this build cannot read).
std::optional<std::vector<CuePoint>> replacedCues(const RekordboxBaseline &record, const std::string &cueItemKeyText);
// Every memory cue and loop of the track Seabass took out of rekordbox and
// marked, by the cue rekordbox had.
std::vector<CuePoint> replacedMemoryCues(const RekordboxBaseline &record, const std::string &pathKey);

// What baselineFrom could not place, so a caller can say so rather than
// record a baseline that silently lacks it.
struct BaselineGaps
{
    // sourceIds of rows with no path to key on (pathKeyOf gave "").
    std::vector<std::string> unkeyedTracks;
    // Membership names that match no playlist in `playlists`, or name a
    // folder, as "<sourceId> in <name>". Dropped from every member list.
    std::vector<std::string> unknownMemberships;
    // Playlist paths whose parent path is in no PlaylistInfo. Recorded at
    // the top level (parentId 0).
    std::vector<std::string> orphanPlaylists;
};

// The baseline the readers' view of the rekordbox side gives, every cue
// and rating of Unknown origin: a read cannot tell Seabass's writes from
// the export's, the origin ledger of the saves can (plan step 9).
//
// `stickRelativeOf` turns a Track::filePath (absolute, on whatever mount
// point the stick has today) into the path from the stick root, and
// `pathKeyOf` turns that into the comparison key (the application's
// normalizedPathKey). Both are injected because the domain does not know
// the filesystem or the application layer. A row whose key comes out
// empty is left out and listed in `gaps`.
//
// Members are ordered by PlaylistMembership::position. Entries whose
// position the reader could not determine (-1) follow the positioned
// ones, in the order of `rekordbox`, and ties keep that order too. A
// membership with a playlistId goes to the playlist of that id, one
// without to the first playlist of its path. The parent of "A/B/C" is
// the first playlist whose path is "A/B".
RekordboxBaseline baselineFrom(const std::vector<Track> &rekordbox, const std::vector<PlaylistInfo> &playlists,
                               std::uint64_t pdbSequence,
                               const std::function<std::string(const std::string &)> &stickRelativeOf,
                               const std::function<std::string(const std::string &)> &pathKeyOf,
                               BaselineGaps *gaps = nullptr);

// One entry of a playlist as a reader gives it: the track's key, its
// PlaylistMembership::position (-1 when the reader could not say) and
// the order it was met in.
struct MemberEntry
{
    int position = -1;
    std::size_t seen = 0;
    std::string pathKey;
};

// The pathKeys of `entries` in member order, baselineFrom's rule and the
// planner's and the summary's with it: positioned entries by position,
// unknown positions (-1) after them, ties in the order they were met.
std::vector<std::string> orderedMembers(std::vector<MemberEntry> entries);

// The first occurrence of each key, in order. A track listed twice in one
// playlist is planned by its first entry.
std::vector<std::string> firstOccurrences(const std::vector<std::string> &keys);

// A rating as the merge compares it: unrated and zero stars are one thing
// at the storage level (track.hpp), so 0 reads as nullopt.
std::optional<int> effectiveRating(std::optional<int> rating);

// The name of one item of the three-way merge, the key of
// RekordboxBaseline::declined and of the proposal's rows.
//
// Grammar, fields separated by ':', the pathKey always last so a ':' in
// it needs no escaping (the file layer escapes tabs and newlines):
//
//   track:<pathKey>                    the track's presence
//   playlist:<id>                      a playlist's existence and path
//   member:<playlistId>:<pathKey>      one track's membership of a playlist
//   order:<playlistId>                 the order of a playlist's members
//   rating:<pathKey>
//   comment:<pathKey>
//   cue:hot:<pad>:<pathKey>            hot cue or hot loop on pad <pad>, from 1
//   cue:memory:<ms>:<pathKey>          memory cue at <ms>, rounded
//   cue:loop:<ms>:<pathKey>            memory loop starting at <ms>, rounded
//
// Ids, pads and milliseconds are plain decimal. A memory cue is named by
// its position because it has no other identity; matching within a
// tolerance is the planner's business, which names the item by the
// baseline's position.
struct ItemKey
{
    enum class Kind { Track, Playlist, Member, Order, Rating, Comment, HotCue, MemoryCue, MemoryLoop };

    Kind kind = Kind::Track;
    std::string pathKey;          // all but Playlist and Order
    std::uint32_t playlistId = 0; // Playlist, Member, Order
    int pad = 0;                  // HotCue
    std::int64_t positionMs = 0;  // MemoryCue, MemoryLoop

    bool operator==(const ItemKey &) const = default;
};

std::string itemKey(const ItemKey &key);
// nullopt for anything the grammar above does not produce, including a
// number with trailing garbage or an empty pathKey.
std::optional<ItemKey> parseItemKey(const std::string &text);

std::string trackItemKey(const std::string &pathKey);
std::string playlistItemKey(std::uint32_t id);
std::string memberItemKey(std::uint32_t playlistId, const std::string &pathKey);
std::string orderItemKey(std::uint32_t playlistId);
std::string ratingItemKey(const std::string &pathKey);
std::string commentItemKey(const std::string &pathKey);
// Hot cue by pad, memory cue or loop by rounded position.
std::string cueItemKey(const std::string &pathKey, const CuePoint &cue);

// A recorded playlist or folder whose rekordbox id rekordbox has since
// given to another item (#99, the planner's reusedForAnother) is an item
// of the plan of its own, deleted, beside the create of the new item
// under playlist:<id>. Its key is the plan's alone:
//
//   reused:<id>:<recorded path>
//
// It is outside the grammar above (parseItemKey gives nullopt) and never
// written to a record: rekordbox no longer has the old item, so the next
// record holds no entry for it, whatever the save did with it. Left
// unticked, Engine's copy stays as a playlist rekordbox does not know,
// like any Engine-only playlist. Among the keys of keepPreviousItems and
// the `offered` of nextBaseline it says that `previous`'s playlist <id>,
// while still at <recorded path>, is not the item rekordbox now has
// under <id>.
struct ReusedPlaylistKey
{
    std::uint32_t id = 0;
    std::string recordedPath;
};
std::string reusedPlaylistItemKey(std::uint32_t id, const std::string &recordedPath);
std::optional<ReusedPlaylistKey> parseReusedPlaylistItemKey(const std::string &text);

// One write Seabass made onto the rekordbox side of a stick (a sync
// from Engine, a restore, the cue editor), keyed for the baseline.
struct SeabassWrite
{
    std::string pathKey;
    // The track's whole cue set as written; nullopt when no cues were
    // written, which is not the same as writing none.
    std::optional<std::vector<CuePoint>> cues;
    // The stars written, 0 to 5; nullopt when no rating was.
    std::optional<int> rating;
    // The comment written; nullopt when none was, "" when one was cleared.
    std::optional<std::string> comment;
    // The genre written (#370); nullopt when none was, "" when one was
    // cleared. The genre itself goes into the record's companion; the
    // record keeps only seabassGenreMarker(genre) as a declined entry.
    std::optional<std::string> genre;
    // The cue set rekordbox had just before the write, where the writer
    // knows it (Browse's cue edits, #560). A cue the write left as rekordbox
    // had it, where that already differed from the record, is not the
    // write's: the record keeps its own value and mark of it.
    std::optional<std::vector<CuePoint>> cuesBefore;
    // The write moved the track's cues with its grid (Analyse Again, Restore
    // Analysis, #586): cues[i] is cuesBefore[i] at its new place. Engine's
    // cues of the file, from and to: also one that stayed where it was.
    bool cuesMoved = false;
    std::vector<std::pair<CuePoint, CuePoint>> engineMoved;
};

// The origin ledger: each written track's cues become the written set,
// every cue of Seabass origin, and its rating the written one (0 stars
// recorded as unrated, as the readers give it), of Seabass origin, and its
// comment the written one, with seabassCommentMarker(comment) as the
// record's declined entry under the comment's key: the record's tracks
// have no place for a comment's origin, its declined entries take any
// text (#108). A genre written leaves seabassGenreMarker(genre) under
// genreItemKey(pathKey) the same way (#370). Every
// row of the track's pathKey is updated. The written values are what the
// rekordbox side holds for those items now, so they are a valid base for
// them whether or not the baseline is current. Returns the pathKeys of
// writes for a track the baseline does not list, which are left out: a
// track row needs more than a write knows. Before a track's cues become
// the written set, what the write replaced is marked (replacedCues, #560).
// Of cues moved with their grid (cuesMoved), one rekordbox had otherwise
// than the record stays the record's, moved as Engine's was, or without one
// there as rekordbox's; a "no" to such a cue moves along (#586).
std::vector<std::string> recordSeabassWrites(RekordboxBaseline &baseline, const std::vector<SeabassWrite> &writes,
                                             const std::set<std::string> &cueKeysLeft);

// The marks of `cueKeys` go (#560): cues both libraries hold again as the
// mark says rekordbox had them (EngineUpdateProposal::cueMarksSettled).
void dropSettledCueMarks(RekordboxBaseline &record, const std::vector<std::string> &cueKeys);

// The declined entry that says Seabass wrote `comment` (#108): "written "
// and a hash of the text. It holds only while the record's comment is that
// text, so a comment that moved on since leaves it stale, and harmless.
// Never equal to a state hash, so no decline is taken for it; a Seabass
// build without it reads it as a decline that never matches.
std::string seabassCommentMarker(const std::string &comment);

// A track's genre (#368): "genre:<pathKey>". Outside the record's grammar
// (parseItemKey gives nullopt): the record's companion keeps the genres
// (rekordbox_baseline_more_file.hpp), and the record keeps only a decline
// of the item, under this key, with rekordbox's genre folded as its state,
// or the mark of a genre Seabass wrote.
std::string genreItemKey(const std::string &pathKey);

// The declined entry that says Seabass wrote `genre` into export.pdb
// (#370), built as seabassCommentMarker is, and as stale and harmless once
// rekordbox's genre moves on. Seabass 1.0 reads it as any declined entry;
// its other saves keep it, and its Sync drops it, as it keeps only the
// declines of items it offered (engine_update_planning.cpp, planGenre).
std::string seabassGenreMarker(const std::string &genre);

// Puts back, in `next`, the value `previous` had for each item in `keys`
// (itemKey grammar; anything else is ignored), so the item comes up again
// next time as it did this time. No previous baseline, or one without the
// item, means the item was absent from it and is taken out of `next`. Per
// kind:
//
//   track       presence only: a row previous had and next lacks is put
//               back whole, a row next has and previous lacked is taken
//               out; a row both have is left as next has it
//   playlist    path, parent and folder flag; put back with no members
//               (each member is an item of its own) or taken out. Where
//               next holds the id as the other kind (a folder for a
//               playlist, or the reverse), previous's item whole, its
//               members and their order with it: next's are another
//               item's
//   member      the track's entries in that playlist: next's taken out,
//               previous's put back at their indexes (clamped)
//   order       the members previous has, in the places they take in
//               next, put back in previous's order (first entries of a
//               track listed twice); members come and go only as
//               items of their own, and a playlist previous lacks keeps
//               next's order
//   rating, comment, cue
//               the value on every row of the track next has; a cue is
//               every cue of that key, with its origin; and the
//               declined entry of the key, previous's or none (an
//               answer remembered with the value, #440)
//
// Tracks and playlists are settled before members, members before
// orders, and orders before values, whatever the order of `keys`.
//
// A track, playlist or entry put back has the origin `previous` gives it
// (#559, itemOrigin), Unknown where `next` keeps origins and `previous`
// did not; one taken out has none.
//
// A reused-id key (reusedPlaylistItemKey) among `keys` puts nothing
// back: it makes the playlist, member and order keys of its id read
// `previous` as lacking that playlist while previous still has it at the
// recorded path, since previous's playlist there is another item.
void keepPreviousItems(RekordboxBaseline &next, const RekordboxBaseline *previous, const std::set<std::string> &keys);

// The baseline a save of Sync after Rekordbox Export records (plan, "When
// the baseline is written", case 1): every item advances to rekordbox as
// it is now (`rekordboxNow`, `playlists`, `sequence`, through
// baselineFrom and the same two path functions), except the items the
// proposal `offered` that the save did not apply (`applied`) and every
// `declined` one, which keep their value from `previous`
// (keepPreviousItems). Already-level items are in neither list and
// advance.
//
// `declined` maps itemKey to rekordbox's state hash when declined, and
// becomes the x entries; an x entry of `previous` for an item kept here
// and not declined again is carried, so an item the planner suppressed
// as declined stays declined. A cue or rating that advances with the
// value `previous` had keeps `previous`'s origin: the value did not
// change, so neither did who put it there. engineUuid is `previous`'s;
// recordedAtUnix and writer are left for the writer to fill.
//
// A reused-id key in `offered` (reusedPlaylistItemKey) is not an item of
// the record: whether applied, declined or left, it only makes the
// items kept from `previous` read previous without the old playlist
// (keepPreviousItems), and it is never recorded as declined; nor is any
// decline `previous` holds for that old playlist (its playlist, member and
// order keys), which was made about another item.
//
// A playlist Seabass renamed or moved that rekordbox still has at its old
// name (#562, playlists_renamed_here.hpp) keeps the new one, and its note,
// unless its rename back was applied.
//
// Seabass's own writes of the same save (restores onto rekordbox) are not
// known here; the save merges them afterwards (recordSeabassWrites).
//
// `tracksMissing`: the read left track entries of a damaged export.pdb out
// of `rekordboxNow` (#508, domain::CatalogDamage::tracksMissing).
RekordboxBaseline nextBaseline(const RekordboxBaseline *previous, const std::vector<Track> &rekordboxNow,
                               const std::vector<PlaylistInfo> &playlists, std::uint64_t sequence,
                               const std::set<std::string> &offered, const std::set<std::string> &applied,
                               const std::map<std::string, std::string> &declined,
                               const std::function<std::string(const std::string &)> &stickRelativeOf,
                               const std::function<std::string(const std::string &)> &pathKeyOf,
                               BaselineGaps *gaps = nullptr, bool tracksMissing = false);

// Engine after a save, as adoptAgreed compares it: its tracks under the
// record's keys, its playlists by path.
struct EngineAfterSave
{
    struct Track
    {
        std::optional<int> rating;
        std::string comment;
        int rows = 1;  // more than one for a file: which is meant is not known
    };
    struct Node
    {
        bool folder = false;
        int count = 1;  // more than one node at the path: which is meant is not known
        std::vector<std::string> members;
        std::vector<std::string> titles;  // top level first; empty when not known
        // The save made this one or put it at this path; not known is no.
        bool putHereBySave = false;
    };
    std::map<std::string, Track> tracks;
    std::map<std::string, Node> playlists;
};

struct AdoptedChanges
{
    int taken = 0;                  // items the record now has as both libraries have them
    std::vector<std::string> left;  // keys of the items rekordbox has otherwise than the record
    // Who put an item there changed (#559), maybe with nothing else: a
    // track, playlist or entry the save put back is Seabass's. The record is
    // written for it too.
    bool originsChanged = false;
};

// Whether a sync without a record of the track has nothing to settle about
// its rating and comment: each is alike in both, or rekordbox has none and
// Engine's is its own. A question where both have one and they differ, a
// change to sync where only rekordbox has one.
bool ratingAndCommentSettled(std::optional<int> rekordboxRating, const std::string &rekordboxComment,
                             std::optional<int> engineRating, const std::string &engineComment);

// Moves the record on after a save of Seabass's own (#457), item by item
// and only to what rekordbox and Engine now both have: a playlist's place
// and name, each member, the order, a track, its rating, its comment.
// Without it the next sync takes a playlist Seabass deleted for one
// rekordbox deleted, and undoes what the player did with it since. Who
// changed an item, and in how many saves, does not matter: with both alike
// there is nothing left to sync, and a later change is a new one. Whatever
// is not clearly the same in both stays as the record had it, and the next
// sync offers it: changed in one library, two playlists at Engine's path,
// two Engine rows of one file.
//
// `before` and `after` are baselineFrom over export.pdb right before and
// right after the save; the same one twice for a save that left it alone.
// What differs between them is the save's own. That decides only where both
// having it does not say enough:
// - A playlist new to the record, or one whose old path another playlist
//   has now, is taken whole or not at all, unless the save made it so in
//   both: a save into rekordbox alone leaves Engine's old one at the path.
//   Nor one at the recorded place of another that rekordbox has elsewhere.
// - A track new to the record is taken only with nothing to settle about
//   its rating and comment (ratingAndCommentSettled).
// - A playlist whose name or place is still open, and which shares no track
//   with the recorded one or has its old path taken by another: the id may
//   be another playlist's by now. Its list is taken whole where both have
//   the same, or else only the save's own members and moves.
// - A row's id and analysis file, which Engine does not have.
//
// `held`: keys of ratings and comments with an answer that still holds.
// They keep the recorded value, which the answer stands for. Any other
// answer to an item taken here is dropped with the old value.
//
// Cues are recordSeabassWrites'; a row that comes new is taken as `after`
// has it, so the caller fills in its cues first. The sequence is the
// caller's.
//
// Who put an item there (#559, itemOrigin): a track taken goes by its rows'
// makers; a playlist or an entry taken is Seabass's where `before` lacked
// it, so the save made it, and Unknown where `before` had it. An item that
// leaves the record takes its origin with it. marksOwnAdditions stays as
// it was. A playlist or folder the save renamed or moved is noted with where
// rekordbox had it (#562, playlists_renamed_here.hpp), and a playlist whose
// tracks it put in another order with the order rekordbox had (#571).
AdoptedChanges adoptAgreed(RekordboxBaseline &record, const RekordboxBaseline &before, const RekordboxBaseline &after,
                           const EngineAfterSave &engine, const std::set<std::string> &held = {});

}  // namespace seabass::domain
