// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "domain/engine_update_planning.hpp"

namespace seabass::infrastructure::engine
{

// Playlist entries in m.db that name a Track row that does not exist. A
// player skips them, and the Engine reader drops them (no Track row
// carries the membership), so nothing reading through it could see them:
// WHALESHARK2's "Whaleshark Cooldown" had 8 (#61). Read straight from
// SQLite, read-only.
struct DanglingPlaylistEntries
{
    std::string playlist;  // the playlist's own title (not its path)
    int entries = 0;
};
std::vector<DanglingPlaylistEntries> danglingPlaylistEntries(const std::string &engineLibraryPath);

// Deletes those entries from the m.db at `databaseFile`. Engine's own
// trigger (trigger_before_delete_PlaylistEntity) relinks each playlist's
// chain around a deleted entry, so the rest keep their order. Returns how
// many were deleted; throws when the database cannot be written.
int removeDanglingPlaylistEntries(const std::string &databaseFile);

// Playlist entries the player cannot see: the entry names a track the
// library has (so it is not dangling), but its (databaseUuid, trackId)
// matches no track's (originDatabaseUuid, originTrackId), nor, for a
// track that names no origin, (the library's uuid, id). The player looks
// entries up that way and shows the playlist without them; Seabass wrote
// 120 such entries on WHALESHARK3 before its entries took the track's
// origin uuid (see entityUuidFor in the .cpp). Per playlist, as for
// dangling ones; read-only.
struct UnresolvedPlaylistEntries
{
    std::string playlist;  // the playlist's own title (not its path)
    int entries = 0;
};
std::vector<UnresolvedPlaylistEntries> unresolvedPlaylistEntries(const std::string &engineLibraryPath);

// Repoints those entries in the library at `engineLibraryPath` (a write
// root) to the uuid an entry for their track is written with now: the
// track's originDatabaseUuid, or the library's own for a track naming
// none. Only where that resolves (the track's originTrackId is its id, as
// on every stick seen so far); an entry the list already holds its track
// under the right uuid is a copy nobody can see, and goes. Anything else
// is left as it is and counted. One transaction; every list touched must
// walk in the order it had.
struct RepointedPlaylistEntries
{
    int repointed = 0;
    int removed = 0;
    int leftAlone = 0;
};
RepointedPlaylistEntries repointUnresolvedPlaylistEntries(const std::string &engineLibraryPath);

// A playlist's membership in the library at `engineLibraryPath` (a write
// root: the stick's library or a save's scratch copy), the playlist named
// by its Engine id (resolveEnginePlaylistId below). Add
// appends at the end unless the track is already a member; remove takes
// the track out. Throw when the playlist or the track does not exist.
// Return whether anything changed.
//
// Remove deletes the track's PlaylistEntity rows in one transaction and
// commits only when the rest of the list still walks as one chain in its
// old order (refusing a list whose chain is already broken). It does not use libdjinterop's playlist::remove_track,
// which deletes by the entry's own id while handed the track's (the note
// in libdjinterop_engine_cleanup_writer.cpp). m.db keeps one entry per
// (list, databaseUuid, track), so a track sits in a list once per
// databaseUuid; remove takes out every one.
//
// Add is insertIntoEnginePlaylistById without an anchor. Every entry Seabass
// writes carries the track's originDatabaseUuid, or the library's own
// uuid for a track without one, never simply the library's: the two can
// differ (a restored stick whose Information.uuid was renewed since, see
// entityUuidFor in the .cpp), and the player resolves an entry by
// (databaseUuid, trackId) against the tracks' (originDatabaseUuid,
// originTrackId), so an entry with the library's uuid is not shown.
bool addToEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId);
bool removeFromEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId);

// The ids of the tracks whose file is `filePath` (absolute), read from the
// library at `databaseRoot` (a write root, maybe a scratch copy), by the
// path Engine stores relative to the stick's real library folder
// `realLibraryPath`.
// Every Track row's id and path, as Engine spells it (relative to the
// library folder), read from the library at `databaseRoot` with SQLite
// directly and read-only: one query, for a caller matching paths by its
// own rule (letter case folded the way FAT and exFAT do). Rows with no
// path are left out. Throws when the database cannot be read.
//
// `databaseRoot` is opened as it is, read-only: a save's write root, or a
// copy a read holds (StickDatabaseRead::root()). A stick's own library
// for a read alone only where readWritesBeside() says no: opened
// read-only, a WAL m.db gets a -wal and a -shm beside it that stay (#467).
std::vector<std::pair<std::int64_t, std::string>> engineTrackPaths(const std::string &databaseRoot);
// As engineTrackPaths(), a row with no path too, with an empty one: for a
// caller that has a row's number and asks what it names.
std::vector<std::pair<std::int64_t, std::string>> engineTrackPathsOfEveryRow(const std::string &databaseRoot);

// As engineTrackPaths(), with each row's comment (empty when it has none,
// or the schema has no such column).
struct EngineTrackRow
{
    std::int64_t id = 0;
    std::string path;
    std::string comment;
    // Its stars by LibdjinteropEngineCueWriter::storedAnnotation()'s rule
    // (Track.rating / 20 when above 0): nullopt for none.
    std::optional<int> rating;
    // Track.genre, empty for NULL (#370).
    std::string genre;
};
std::vector<EngineTrackRow> engineTrackRows(const std::string &databaseRoot);

// Read live by default (ReadFor::Writing): a save looks up the rows it is
// writing. A look that only reads the stick passes ReadFor::Reading and
// reads its shared read copy (#110).
//
// By the exact bytes of the path, the row's own spelling first (#103):
// the rows setEngineTrackPath() points elsewhere, where two rows that
// differ only in case are two rows. A change finding the rows the reader
// lists for a file uses EngineTrackFileIndex.
std::vector<std::int64_t> engineTrackIdsForFile(const std::string &databaseRoot, const std::string &realLibraryPath,
                                                const std::string &filePath,
                                                ReadFor purpose = ReadFor::Writing);

// The rows the Engine reader lists for a file, for many files of one
// library (#152): every row whose path, joined to `realLibraryPath`
// lexically as the reader joins it, has the file's
// application::normalizedPathKey, so "../Contents//x.mp3", an absolute
// path or another letter case is found for the file as the reader lists
// it. A row whose joined path is spelled otherwise than the file (its
// separators aside) is not the file's when the stick's folders say the
// two are two files, both there (paths::sameFileOnStick(): a
// case-sensitive stick can hold "A.mp3" beside "a.mp3"); when either is
// not there, or the folders cannot tell, the key decides. So a file not
// there yet when it is looked up (an import before its copy) is answered
// by the key alone, which on a case-sensitive stick can take another
// file's row for its own: a change that wants exactly one row (Import's
// read-back of the row it made) refuses then, any other acts on the rows
// the key gives. Before #152 only Delete Tracks looked a file's rows up
// by the key; every other change used the exact spelling then and did
// not reach that row (#171). With them the rows
// engineTrackIdsForFile() finds, so no lookup finds fewer rows than that
// one. Ascending by id. Reads every row's path once rather than once per
// file.
//
// What it read is kept between calls and checked against the library on
// each one without reading the rows again: a row added since is told by
// the Track table's AUTOINCREMENT counter (sqlite_sequence), which moves
// on every insert and never back, and then the rows above what it said
// before are read (all of them when it went back: a library put back); each
// row the kept keys name for the file is read again by id and kept only
// while its path still has the file's key, which drops a row removed or
// pointed elsewhere since; and the exact lookups are made live every
// time, which finds a row pointed at the file since in the file's own or
// the disk's spelling. What it cannot see is a row pointed at the file
// since in a third spelling: nothing in Seabass writes one (a relink
// writes the disk's spelling, setEngineTrackPath()).
//
// A library without Database2/m.db (Engine 1.x) is looked up by the exact
// lookup alone, as before.
class EngineTrackFileIndex
{
public:
    EngineTrackFileIndex(std::string databaseRoot, std::string realLibraryPath, ReadFor purpose = ReadFor::Writing);

    // The rows of `filePath` (absolute). Throws when the library cannot
    // be read.
    std::vector<std::int64_t> idsForFile(const std::string &filePath);
    // Of the rows idsForFile() finds, by how each is spelled (#435).
    struct Spellings
    {
        // Those whose path, joined as the reader joins it, is spelled
        // exactly as the file (separators aside): where one file's key has
        // several rows, the one a change that wants a single row takes, as
        // rekordbox's lookup puts it first.
        std::vector<std::int64_t> spelledAlike;
        // Those spelled otherwise that the stick's folders say are the
        // file itself, both there (paths::sameFileOnStick()). A row whose
        // file is gone, or that the folders cannot tell, is in neither.
        std::vector<std::int64_t> sameFileElsewhere;
    };
    // The same, and in `spellings` how they are spelled. `ask`:
    // PdbRowWriter::trackIdsForFile()'s, by the same rule.
    std::vector<std::int64_t> idsForFile(const std::string &filePath, Spellings &spellings,
                                         paths::AskWhoseRow *ask = nullptr);

private:
    std::string m_databaseRoot;
    std::string m_realLibraryPath;
    ReadFor m_purpose;
    // The database file read last, the counter it had then (nullopt when
    // it had none to read), and its rows' ids by key.
    std::string m_readFrom;
    std::optional<std::int64_t> m_sequence;
    bool m_read = false;
    std::map<std::string, std::vector<std::int64_t>> m_idsByKey;
    // The stick's folders as listed for paths::sameFileOnStick(), kept as
    // long as this index (for a save, until a change goes back).
    paths::FolderNames m_folders;
};

// Points every Track row for `filePath` at `newFilePath` instead (#103),
// both absolute on the stick, in the library at `databaseRoot` by the
// path relative to `realLibraryPath` as engineTrackIdsForFile reads it:
// Track.path through libdjinterop, and Track.filename in SQL afterwards,
// since libdjinterop derives the filename from the path and never writes
// that column (see the anonymizer). Returns how many rows were pointed,
// 0 when none lists the file; throws when the database cannot be written
// or the new path cannot be made relative to the library.
int setEngineTrackPath(const std::string &databaseRoot, const std::string &realLibraryPath,
                       const std::string &filePath, const std::string &newFilePath);

// How many playlists (or folders) spell `playlistPath` ("Folder/List"):
// more than one when two share a name in one folder, or a name holds a
// "/" that reads as a folder. Only exactly one can be edited by path.
// Read live by default, as engineTrackIdsForFile() is.
int enginePlaylistCountAtPath(const std::string &engineLibraryPath, const std::string &playlistPath,
                              ReadFor purpose = ReadFor::Writing);

// How many tracks the playlists spelling `playlistPath` hold between them
// (Engine keeps tracks on a row that holds others as well). Read live by
// default, as enginePlaylistCountAtPath() is.
int enginePlaylistTracksAtPath(const std::string &engineLibraryPath, const std::string &playlistPath,
                               ReadFor purpose = ReadFor::Writing);

// Every playlist and folder in the library, depth first in Engine's
// order, each with its path as the Engine reader spells it, whether it
// has children (Engine's only notion of a folder), and how many
// playlists spell that path (enginePlaylistCountAtPath's reading, taken
// in the same walk). A playlist Seabass made as a folder and that holds
// no child yet reads as a folder too, through the side store's mark (see
// engineMarkedFolderIds). For Sync after Rekordbox Export's planner.
// Throws when the library cannot be opened.
std::vector<domain::EnginePlaylistInfo> listEnginePlaylists(const std::string &engineLibraryPath);

// The same playlists, in the order the player shows them: folders before
// what they hold, siblings by the Playlist table's nextListId chain, and a
// chain that is broken or loops loses and repeats none (the rest follows,
// by id). Marked folders read as folders here too. All of one moment.
// Throws when the library cannot be opened, is being written for as long as
// this waits, or its playlists do not all read: never a part of them (#647).
std::vector<domain::EnginePlaylistInfo> listEnginePlaylistsInPlayerOrder(const std::string &engineLibraryPath);

// Every text value in m.db that names a place under "/PIONEER/": a rekordbox
// import stores its covers there ("image://fileart//media/<label>/PIONEER/
// Artwork/00001/a7.jpg"), so a file in PIONEER can be used by Engine and by
// nothing else (#385). Read from the same copy or open as the other readers
// of m.db. Throws when m.db cannot be read: a caller deciding what is unused
// must not go on without it.
std::vector<std::string> enginePioneerPathStrings(const std::string &engineLibraryPath);

// The library's Information.uuid, read from its database; empty when there
// is none or it cannot be read. Never throws.
std::string engineLibraryUuid(const std::string &engineLibraryPath);

// The ids of the playlists in the library at `engineLibraryPath` that
// Seabass marked as folders in its side store on the stick
// (<stick>/Seabass/engine-folders), so an empty folder it made keeps
// reading as a folder after a restart (#360). A marked row counts only
// while its mark still matches it: the row is there, holds the title and
// parentListId the mark was written with (a reused id does not match),
// and holds no entries since -- the player put tracks into the marked
// folder, so it is a playlist now. Reading never writes to the stick; a
// mark is dropped only inside a save. Empty when there is no store, the
// store cannot be read, or the library cannot be opened. Never throws.
std::set<std::int64_t> engineMarkedFolderIds(const std::string &engineLibraryPath);

// One row of the Playlist table by its id, read from the library at
// `databaseRoot` (a write root: the stick's library or a save's scratch
// copy) in one query together with every id given: its parentListId,
// its title, and how many PlaylistEntity entries it holds. Empty when the
// database cannot be read. For a save keeping the side store's marks in
// step with the rows it writes.
struct EnginePlaylistRowInfo
{
    std::int64_t parentListId = 0;
    std::string title;
    std::int64_t entries = 0;
};
std::map<std::int64_t, EnginePlaylistRowInfo> enginePlaylistRowsInfoById(const std::string &databaseRoot,
                                                                          const std::vector<std::int64_t> &ids);

// The ids of every track some playlist in the library holds, those of
// `except` not counted (the My Tags, #369: engineTagLists()).
std::vector<std::int64_t> engineTracksInAnyPlaylist(const std::string &engineLibraryPath,
                                                    const std::set<std::int64_t> &except = {});

// Removes the tracks with these ids from the library (rows only; the
// files are the caller's), each with every row that names it, through
// removeEngineTrackRows (engine_track_rows.hpp) in one transaction. A
// track still in a playlist is refused with a throw before anything is
// written: Delete Tracks leaves listed tracks alone, and this keeps that
// rule for every caller; removeEngineTrackRows is the removal without it.
// An id with no track is skipped. Returns how many were removed; throws
// when the database cannot be written.
// `except` as in engineTracksInAnyPlaylist(): the track goes out of those.
int removeEngineTracks(const std::string &engineLibraryPath, const std::vector<std::int64_t> &trackIds,
                       const std::set<std::int64_t> &except = {});

// Deletes the playlist with this id with every playlist below it, from the library at `engineLibraryPath` (a write root). Each
// playlist's entries are cleared first: m.db only cascades them with
// foreign keys on, which nothing guarantees. Tracks stay. Returns how many
// playlists went, 0 when there is no such playlist any more: nothing is left
// to delete then. Throws, with nothing deleted, when the database cannot be
// written or the playlist or an entry survives.
int deleteEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId);

// Creating, renaming and ordered inserting, for a sync that follows
// rekordbox's playlist tree. Like the writers above they work on a write
// root (the stick's library or a save's scratch copy), name a playlist by
// its Engine id or by its list of titles from the top down, never by one
// joined "Folder/List" spelling, and throw std::runtime_error for every
// refusal, before anything is written, as well as when the database
// cannot be written or a write does not read back as asked.
//
// m.db keeps titles unique within one parent (C_NAME_UNIQUE_FOR_PARENT),
// so two playlists read the same only when a title holds a "/": a root
// playlist titled "A/B" and a list "B" in a folder "A" both read as "A/B".
// Titles tell them apart. Creating and renaming still count the playlists
// that would read as the new spelling (enginePlaylistCountAtPath's
// reading) and refuse a write that would make two read the same.
//
// How the chains stay walkable. Engine orders playlists and their entries
// as linked lists: Playlist.nextListId among the children of one parent,
// PlaylistEntity.nextEntityId within one list, 0 ending each. libdjinterop
// reads both by starting at the row whose next is 0 and following, for
// each row, the one row that points at it, back to the head
// (playlist_entity_table::get_for_list, playlist_table's sort_ids). A
// broken link therefore does not fail: everything ahead of the break is
// silently left out, and the player shows the list shortened. A list with
// no row ending in 0 trips an assert, undefined in a release build.
//
// These three write m.db with SQL, the statements libdjinterop's
// playlist_table and playlist_entity_table run, in one transaction per
// call: its public playlist handles carry no id, its table classes come
// in a 2.x and a 3.x flavour (the 2.x one will not open a 3.x library),
// and its set_parent is wrong (below).
//
// - createEnginePlaylist inserts each new playlist with nextListId 0 and
//   Engine's own triggers (trigger_before_insert_List and
//   trigger_after_insert_List) point the parent's previous last child at
//   it, as create_root_playlist and create_sub_playlist do.
// - renameEnginePlaylistById within one parent changes the title only. A move
//   runs playlist_table::update's four statements with nextListId 0 (Engine
//   has no UPDATE trigger for this): the playlist is unlinked from its old
//   siblings and appended to the new parent's children. It is not
//   playlist::set_parent: that keeps the old nextListId, so a playlist
//   that was not its old parent's last child points into the old folder
//   from the new one and is missing from the new folder's children
//   (engine_playlists_test pins it).
// - insertIntoEnginePlaylistById adds the entry with the anchor's old
//   nextEntityId (or 0 to append) and points the one entry that had that
//   next (the anchor, or the old last entry) at it, as add_track_after and
//   add_track_back do through playlist_entity_table::add. Entries have no
//   insert trigger; trigger_before_delete_PlaylistEntity relinks around a
//   deleted one.
//
// Each function walks the chains it touched itself afterwards, from the
// head, and throws (rolling the transaction back) when one does not reach
// every row or the result is not what was asked.

// Creates the playlist named by these titles from the top level down, and
// every playlist above it that does not exist yet, as an empty folder. A
// title may hold a "/" and stays one playlist ({"A / B"} is one playlist
// at the top, never "A " holding " B"); each level is found by its parent
// and its own title. In Engine a folder is any playlist with children, so
// an existing playlist with entries can hold the new one. Each new
// playlist goes last among its siblings. Refuses no titles or an empty
// one, a title with ";" (Engine will not take one), titles that already
// name a playlist, a prefix that names more than one, and a missing
// prefix some playlist already spells further down (creating it would
// make that spelling ambiguous). spellingMayRepeat is for a caller that
// finds every playlist by its titles (#347's export): it skips the
// refusals that keep the joined spelling unique ("AC/DC" beside a folder
// "AC" holding "DC" are two playlists then); the same title twice in one
// folder is still refused. Returns the new playlist's id.
std::int64_t createEnginePlaylist(const std::string &engineLibraryPath, const std::vector<std::string> &titles,
                                  bool spellingMayRepeat = false);

// Renames the playlist with this id to toTitles, from the top level down:
// a new title within the same parent, or a move into the existing
// playlist those titles' parent names (moved last among its new
// siblings). A title may hold a "/" and stays one playlist ({"A / B"}
// renames to one top-level playlist, never to " B" in a folder "A "). The
// new parent of a move is found level by level, by its parent and its own
// title, and its spelling must name it alone. The playlist keeps its id,
// its entries in their order, and its own children, which move with it.
// Refuses toTitles that already name a playlist, for a move a new parent
// that does not exist or is ambiguous (the sync creates parents first,
// through create rows the rename depends on), a move into the playlist
// itself or below it, and a rename that would make one of its children's
// paths ambiguous. Titles that only change the last one are a rename in
// place: the playlist keeps its own parent. Returns false when nothing
// changes, true when it renamed. Where the titles name no playlist and a
// spelling decided instead (a rename in place by the old parent's
// spelling, #331, or the one folder spelled like the titles' parent, a
// library made before #327), a line saying so goes to `notes` for the
// caller's save log; to std::cerr when notes is null.
// `spellingMayRepeat`: everything goes by the titles alone, and another
// playlist may spell the new path, or a child's: for the tags' playlists
// (engine_tag_tree.hpp), which nobody finds by a path.
bool renameEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                              const std::vector<std::string> &toTitles, std::vector<std::string> *notes = nullptr,
                              bool spellingMayRepeat = false);

// How many smart playlists (the Smartlist table, Engine 3) are filed by
// a path at or below the playlist with this id, found by its parent chain: Engine keeps a smart playlist's place
// as its parent's and its next sibling's paths, titles joined by ";"
// with one after the last (the PlaylistPath view's spelling), not by id.
// Renaming that playlist would leave them pointing at a path that is gone,
// which renameEnginePlaylistById does not follow; a caller leaves the
// library alone instead. A "/" in a title cannot make another playlist's
// smart playlists count here. 0 for a library with no Smartlist table;
// throws when the id is no playlist any more.
int engineSmartlistsFiledUnder(const std::string &engineLibraryPath, std::int64_t playlistId);
// The same by the playlist's titles, and without writing: for Browse, which
// asks before it stages a rename or a move.
int engineSmartlistsFiledUnderTitles(const std::string &engineLibraryPath, const std::vector<std::string> &titles);

// What renameEnginePlaylistById(..., toTitles) would refuse that a caller can
// know before writing anything: a title Engine cannot store, or a child of
// the renamed playlist whose new spelling would already belong to a playlist
// outside it (a nested name clash). Empty when it would not refuse for those
// reasons, else a plain reason that follows "Engine DJ" in a sentence ("would
// then have two playlists named ..."). A path that spells no single playlist
// is left to the caller's own counts: empty. RenamePlaylistChange::apply
// refuses a new name holding a ';' before it gets here, so from there the
// ';' answer is never reached; it is for other callers. fromPath is
// matched whole against the spelled paths, never cut; a "/" in one of
// toTitles is part of that title.
std::string engineRenameRefusal(const std::string &engineLibraryPath, const std::string &fromPath,
                                const std::vector<std::string> &toTitles);
// The same for the playlist with this id, which another may spell the path
// of. Throws when the id is no playlist any more.
std::string engineRenameRefusalById(const std::string &engineLibraryPath, std::int64_t playlistId,
                                    const std::vector<std::string> &toTitles);

// Puts the track into the playlist with this id right after the entry
// for afterTrackId. With no anchor, or an anchor that is not in the list
// (the plan's rule: a writer appends when its anchor is missing), it goes
// last. A track already in the list stays where it is and false is
// returned, as addToEnginePlaylistById does: m.db cannot hold a track twice in
// one list (C_NAME_UNIQUE_FOR_LIST), so there is no duplicate to ask for.
// Refuses a track id with no track, and a list whose entry chain is already broken
// (an insert would hide or lose part of it). Returns true when it added.
bool insertIntoEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId,
                                  std::optional<std::int64_t> afterTrackId);

// Every playlist entry for doomedTrackId, in every list, given to
// survivorTrackId instead, for Clean Up merging two copies of a track: an
// entry is repointed where it stands (trackId and databaseUuid, the
// survivor's origin uuid as add writes it; the rest of the list and every
// other entry untouched), or deleted, Engine's trigger relinking round
// it, where the list already holds the survivor. One transaction; each
// list touched must walk as one chain in the order it had, and throws
// otherwise. Returns how many entries were repointed or deleted.
int reassignEnginePlaylistEntries(const std::string &engineLibraryPath, std::int64_t doomedTrackId,
                                  std::int64_t survivorTrackId);

// Puts the track first in the playlist with this id: what a sync asks
// for when no member before it in rekordbox's playlist is in Engine's
// (MembershipEdit's empty anchor), which insertIntoEnginePlaylistById cannot
// say, since it appends without an anchor. The new entry points at the
// old head and no entry points at it. Into an empty list it is the one
// entry. A member stays where it is and false is returned. Refuses as
// insertIntoEnginePlaylistById does. Returns true when it added.
bool insertAtStartOfEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                                       std::int64_t trackId);

// The track ids of the playlist with this id in its order, walking the
// entry chain from the head; a track Engine lists under two databaseUuids
// is there twice. Throws when the chain does not walk.
std::vector<std::int64_t> engineTrackIdsInPlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId);
// The same ids in no particular order, for a look that only reads the
// stick (ReadFor::Reading: from its shared read copy, never opened for
// writing, #110); ReadFor::Writing is the call above. Throws when the
// library cannot be read.
std::vector<std::int64_t> engineTrackIdsInPlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                                                       ReadFor purpose);

// Moves the track's entry in the playlist with this id to right after
// the entry for afterTrackId, or first with no anchor: Browse's move
// within a playlist. The entry is relinked in place, with the pointer
// updates insertIntoEnginePlaylistById and Engine's delete trigger make, in
// one transaction, so the row keeps its id, databaseUuid and
// membershipReference (a player's own entry stays the player's) and the
// list is never left without it. Refuses as insertIntoEnginePlaylistById
// does, and a track the list does not hold exactly once, an anchor it
// does not hold, or the track as its own anchor. Returns false, writing
// nothing, when the track is there already.
bool moveInEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId,
                              std::optional<std::int64_t> afterTrackId);

// The whole playlist with this id in the order given: its entries relinked
// in one transaction, each row keeping its id, databaseUuid and
// membershipReference. `order` is the list's own tracks, each once; a list
// holding one twice, or an order of other tracks, is refused. Returns
// false, writing nothing, when it is in that order already.
bool reorderEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                               const std::vector<std::int64_t> &order);

// Writing by the playlist's Engine id (#324). A spelled path is a poor
// address: two playlists in different folders may spell one path when a
// title holds a "/", and a caller that cut the path itself would cut a
// title in two. The caller resolves once, at staging, and writes by id:
// the functions below take the Playlist.id the resolver returns, name no
// path, and throw std::runtime_error when the id is no playlist any more;
// a message names the path the id spells now. There are no forms taking a
// joined "Folder/List" spelling: cutting one at "/" would cut a title.
//
// The playlist's id from the titles that name it, from the top level
// down, each level found among the children of the one above (a "/" in a
// title stays in that title).
// Refuses, before anything is written, when no playlist matches (it may
// have been renamed or removed since it was read: the page is opened again)
// and when more than one does (rename one in Engine DJ). Needs a write root: they open m.db read-write (BEGIN IMMEDIATE,
// rolled back), as the writers do; so does enginePlaylistIdsAtPath below.
std::int64_t resolveEnginePlaylistId(const std::string &engineLibraryPath, const std::vector<std::string> &titles);
// Every playlist these titles name (none, one, or more), never throwing
// for a count. Needs a write root, as resolveEnginePlaylistId does.
std::vector<std::int64_t> enginePlaylistIdsByTitles(const std::string &engineLibraryPath, const std::vector<std::string> &titles);

// The ids of every playlist spelling `playlistPath`: none, one, or more.
std::vector<std::int64_t> enginePlaylistIdsAtPath(const std::string &engineLibraryPath, const std::string &playlistPath);

// The titles of the playlist with this id and of every folder above it, top
// level first, from its parent chain: a "/" inside a title stays in that
// title. Throws when the id is no playlist any more.
std::vector<std::string> enginePlaylistTitlesOfId(const std::string &engineLibraryPath, std::int64_t playlistId);

// The spelled paths of every playlist below the one with this id, by its
// parent chain and not by path prefix: a top-level "A/B" is not below the
// folder A. Throws when the id is no playlist any more.
std::vector<std::string> enginePlaylistPathsBelowId(const std::string &engineLibraryPath, std::int64_t playlistId);

// Moves the playlist (or folder) with this id into `newParentId` (0 = the
// top level), before the sibling `beforeId` or last. Same parent: a
// reorder. Its entries and children go with it untouched; both sibling
// chains are walked back before committing. Throws std::invalid_argument
// for a missing id, a target inside the playlist, a target that holds
// tracks and has no children (a playlist, not a folder), a title already
// in the target, a `beforeId` not in the target, or a respelled child
// path that another playlist already spells. False when already there.
bool moveEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t newParentId,
                            std::optional<std::int64_t> beforeId = std::nullopt);

// One child of a playlist (or of the top level) as Engine keeps it: its
// id and its own title.
struct EngineSibling
{
    std::int64_t id = 0;
    std::string title;
};

// The children of the playlist `parentId` (0: the top level) in Engine's
// order, their nextListId chain walked from its head. Nullopt when that
// chain does not walk (two heads, a loop, a link out of the level): the
// order the players show there is not known. Needs a write root, as
// enginePlaylistIdsByTitles does.
std::optional<std::vector<EngineSibling>> engineChildrenInOrder(const std::string &engineLibraryPath,
                                                                std::int64_t parentId);

// Puts the children of `parentId` (0: the top level) into the order of
// `orderedIds`, which must be exactly those children, each once
// (std::invalid_argument otherwise, nothing written). One transaction:
// every child's nextListId flipped negative (clear of the UNIQUE
// (parentListId, nextListId)), then each pointed at the next in the new
// order, then read back (the chain walks in the new order, no child's
// entries changed) before the commit. A failure at any step rolls the
// whole relink back, so m.db reads as it did. Throws std::runtime_error,
// writing nothing, when the chain does not walk now. Titles and parents
// stay, so folder marks and smart playlists filed by path are not
// touched. False, writing nothing, when the order is that already.
bool reorderEnginePlaylistSiblings(const std::string &engineLibraryPath, std::int64_t parentId,
                                   const std::vector<std::int64_t> &orderedIds);

// Makes each playlist hold exactly these tracks, each once, in this order,
// all of them in one transaction (a tag may have thousands, #369). An entry
// whose track stays keeps its row; a new one carries the track's origin uuid
// as addToEnginePlaylistById()'s does. Each list must read back as asked.
// Refuses an id that is no playlist, a track that is not there and a chain
// that does not walk. Returns how many playlists changed.
struct EnginePlaylistTracks
{
    std::int64_t playlistId = 0;
    std::vector<std::int64_t> tracks;
};
int setEnginePlaylistTracks(const std::string &engineLibraryPath, const std::vector<EnginePlaylistTracks> &lists);

// Test hook: called after each step of reorderEnginePlaylistSiblings's
// relink, before its commit, with the step's number from 1. A throw from
// it fails the relink there, as a write that fails halfway would.
inline std::function<void(int step)> &engineRelinkStepForTesting()
{
    static std::function<void(int)> hook;
    return hook;
}

}  // namespace seabass::infrastructure::engine
