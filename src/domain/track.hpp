// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "domain/my_tags.hpp"

namespace seabass::domain
{

// A hot cue or memory cue found on a track, normalized across the rekordbox
// and Engine library formats.
struct CuePoint
{
    enum class Kind { Memory, Hot };

    Kind kind = Kind::Memory;
    int hotCueNumber = 0;  // meaningful only when kind == Hot
    double positionMs = 0.0;
    std::string color;  // adapter-specific color representation (e.g. "#RRGGBB" or a named id)
    std::string comment;
    // True if this is a loop -- the player repeats between positionMs
    // ("loop-in") and loopEndMs ("loop-out") rather than sitting at a
    // single point. Orthogonal to kind: both rekordbox's memory-cue list
    // and its hot-cue list can hold a loop (confirmed via
    // specs/rekordbox_anlz.ksy's cue_extended_entry.type), matching
    // Engine's own separate hot-loop slots (djinterop::track::loops()).
    // On the hardware, a hot cue slot is either a cue or a loop, never
    // both -- callers that write hot cues/loops are expected to enforce
    // that themselves (see AddCueController). Appended after the
    // original fields (rather than inserted earlier) so existing
    // 5-positional-argument aggregate-inits across the test suite keep
    // mapping kind/hotCueNumber/positionMs/color/comment correctly and
    // just default isLoop/loopEndMs, instead of every one of them
    // needing an update for an unrelated field.
    bool isLoop = false;
    double loopEndMs = 0.0;  // meaningful only when isLoop
    // Read from a rekordbox analysis file where Seabass encoded the cue
    // afresh, without a name (rekordbox::isBareSeabassEntry()): a name or
    // colour it had before went with that write, not by the DJ's hand
    // (#239). Only the cue origins' restore asks.
    bool bareSeabassEntry = false;
    // rekordbox's palette code, beside the RGB in its analysis files; 0 for
    // none, as on a cue Seabass encodes and on every other format's.
    std::uint8_t paletteCode = 0;
    // Set by a cue sync, for the writers (#549): the DJ picked this cue's
    // side in a question and it has a typed name, so the name goes over the
    // one the target has. Unset, a typed name there stays (keptCueName()).
    bool nameDecided = false;
    // Read from an Engine row that holds no sample rate, while its file gave
    // none either: placed at the reader's 44.1 kHz guess (#433). The file
    // that decides whether that was right, empty when no file can. Goes along
    // wherever the cue is copied or merged, or gives another its place
    // (takePlaceOf()), is part of no comparison, and refuses the write
    // unless the file turns out to have that rate (refuseCuesReadAtAGuess()).
    std::optional<std::string> guessedRateOf;

    // This cue at the place `other` has in another list: the only way to do
    // that. A position taken without its mark is a guess nobody can tell
    // from a place that was read (#433). A mark of its own stays: which cues
    // are the same was decided with that guess.
    void takePlaceOf(const CuePoint &other)
    {
        positionMs = other.positionMs;
        takeLoopEndOf(other);
    }
    void takeLoopEndOf(const CuePoint &other)
    {
        if (isLoop) {
            loopEndMs = other.loopEndMs;
        }
        if (other.guessedRateOf) {
            guessedRateOf = other.guessedRateOf;
        }
    }
};

// Whether any of them was placed at a guessed rate (guessedRateOf).
inline bool anyCueAtAGuess(const std::vector<CuePoint> &cues)
{
    for (const CuePoint &cue : cues) {
        if (cue.guessedRateOf) {
            return true;
        }
    }
    return false;
}

// A cue comment as Seabass keeps it: without trailing NUL characters.
// rekordbox stores its comments with one (its automatic hot cues say
// "1.1Bars\0" in the ANLZ file), and Seabass 1.0.x carried that NUL into
// Engine's quickCues labels (#100). Every reader of a cue comment or
// label takes them off, so "1.1Bars\0" and "1.1Bars" are one label
// wherever they meet, and every writer of one does too, so none is
// written again. Only trailing NULs: nothing else is trimmed.
inline std::string withoutTrailingNuls(std::string text)
{
    while (!text.empty() && text.back() == '\0') {
        text.pop_back();
    }
    return text;
}

// "Cue 3" or "Loop 3" on pad 3: what Engine OS calls a cue nobody named
// (the cue-offsets fixture, WHALESHARK2).
inline bool isEngineDefaultCueName(const CuePoint &cue)
{
    const std::string pad = std::to_string(cue.hotCueNumber);
    const std::string name = withoutTrailingNuls(cue.comment);
    return cue.kind == CuePoint::Kind::Hot && (name == "Cue " + pad || name == "Loop " + pad);
}

// "1.1Bars": what rekordbox calls a hot cue it set itself.
inline bool isRekordboxAutomaticCueName(const std::string &comment)
{
    const std::string name = withoutTrailingNuls(comment);
    const std::size_t dot = name.find('.');
    const auto digit = [&](std::size_t i) { return name[i] >= '0' && name[i] <= '9'; };
    if (dot == std::string::npos || dot == 0 || name.size() != dot + 6 || name.compare(dot + 2, 4, "Bars") != 0) {
        return false;
    }
    for (std::size_t i = 0; i < dot; ++i) {
        if (!digit(i)) {
            return false;
        }
    }
    return digit(dot + 1);
}

// Whether a DJ gave the cue its name: it has one, and it is none a program
// gives by itself. A loop's "Loop 3" counts as Engine's on any pad: a sync
// may put the loop on another pad than Engine has it on (#516).
inline bool isTypedCueName(const CuePoint &cue)
{
    const std::string name = withoutTrailingNuls(cue.comment);
    const bool loopName = cue.isLoop && name.size() == 6 && name.compare(0, 5, "Loop ") == 0 && name[5] >= '1'
        && name[5] <= '8';
    return !name.empty() && !loopName && !isEngineDefaultCueName(cue) && !isRekordboxAutomaticCueName(name);
}

// The name a cue the target keeps has after a sync wrote `written` over it
// (#549). A typed one stays unless the DJ decided for the written one
// (nameDecided). Any other gives way to a typed one, and to rekordbox's own
// label where there is none or only Engine's "Cue 3". Never cleared.
inline std::string keptCueName(const CuePoint &onTarget, const CuePoint &written)
{
    const std::string had = withoutTrailingNuls(onTarget.comment);
    const std::string name = withoutTrailingNuls(written.comment);
    if (isTypedCueName(written)) {
        return isTypedCueName(onTarget) && !written.nameDecided ? had : name;
    }
    const bool nothingSaid = !isTypedCueName(onTarget) && !isRekordboxAutomaticCueName(had);
    return isRekordboxAutomaticCueName(name) && nothingSaid ? name : had;
}

// Whether Engine can hold this memory cue. Engine keeps one memory-style
// cue per track (its main cue) as a sample offset, and offset 0 is how it
// spells "no cue set": a memory cue at 0:00 written there reads back as
// no cue at all. It is also Engine's default -- a track with no main cue
// cues at its start -- so there is nothing to write and nothing missing.
// The sync planner and the Engine cue writer share this one rule, so what
// the planner expects Engine to end up with is what the writer stores.
//
// `shiftMs` is the Engine track's Track::engineCueWriteShiftMs (#50): a cue
// on rekordbox's timeline lands at positionMs - shiftMs on Engine's, so
// one inside an MP3's lead-in lands at or before Engine's 0 and is as
// unrepresentable as one at 0:00.
inline bool engineCanHoldMemoryCue(const CuePoint &cue, double shiftMs = 0.0)
{
    return cue.kind != CuePoint::Kind::Memory || cue.positionMs - shiftMs > 0.0;
}

// A loop whose end lies before its start is clamped to its start: the
// rule dj-data-converter applies to a rekordbox position mark whose End
// is before its Start (#51). A player cannot repeat between two points
// the wrong way round, and two sources holding the same turned-round
// loop must read as the same loop, or every comparison and every sync
// sees a difference that is not one. Every reader of cues takes this,
// so what Seabass shows, compares and writes back is a loop that ends at
// or after its start (the XML export has always written End as
// max(Start, End) the same way).
inline void clampLoopEndToStart(CuePoint &cue)
{
    if (cue.isLoop && cue.loopEndMs < cue.positionMs) {
        cue.loopEndMs = cue.positionMs;
    }
}

// One playlist a track belongs to, with its position within that specific
// playlist (0-based; -1 if the reader couldn't determine it), lets
// callers sort a playlist-filtered view back into its original order.
struct PlaylistMembership
{
    std::string name;  // full path, e.g. "Techno/Peak Time"
    int position = -1;
    // The catalog's own id of the playlist where the reader knows it
    // (export.pdb's playlist id), 0 otherwise. Two playlists can share a
    // name at one level, and only the id says which of them holds the
    // track; with 0, the name decides.
    std::uint32_t playlistId = 0;
    // The titles of the playlist and of every folder above it, top level
    // first, where the reader knows them: `name` is them joined with "/",
    // but a title may itself hold a "/", so `name` cannot be cut back into
    // them (#324). Empty: not known, and `name` is one title. As
    // PlaylistInfo::titles.
    std::vector<std::string> titles;
};

// One node of a source library's playlist tree, as a reader gives it:
// what Track::playlists cannot say (folders, empty playlists, and which
// of two same-named playlists a membership means).
//
// The id and parentId are the node's identity: a spelled path is an
// ambiguous identifier (two nodes can share one, and a name can itself
// contain a "/"), the ids are not. Anything that rebuilds a tree copies
// from these fields, never from the joined path.
struct PlaylistInfo
{
    std::string path;  // "Folder/List", spelled for display only
    bool folder = false;
    std::uint32_t id = 0;
    std::uint32_t parentId = 0;  // 0 at the top level, as export.pdb has it
    std::string name;            // the node's own name, not the joined path
    // Where the source lists this node among its siblings (export.pdb's
    // sort_order). Siblings with equal values keep id order. A reader
    // that cannot say leaves 0 for all, which also means id order.
    std::uint32_t sortOrder = 0;
    // The titles of the node and of every folder above it, top level
    // first, when the reader knows them: `path` is them joined with "/",
    // but a title may itself hold a "/", so `path` cannot be cut back into
    // them (#327). Empty: not known, the path is cut at its slashes. A
    // stopgap for #324's playlist path type, as EnginePlaylistInfo::titles.
    std::vector<std::string> titles;
};

// The two authored fields of a track that are not cues, as a reader puts
// them into Track::rating and Track::comment.
struct TrackAnnotation
{
    std::optional<int> rating;
    std::string comment;

    bool operator==(const TrackAnnotation &) const = default;
};

// One format's row for a file: which format wrote it, and its row id
// there. Not "which library" -- see Track::catalogRows.
struct CatalogRowRef
{
    std::string format;
    std::string sourceId;
    // This row's own cues, as that catalog holds them.
    //
    // Carried because the folded Track::cues above is the UNION across
    // every row, and a writer needs to know what THIS catalog has. Clean
    // Up lost cues on exactly that difference: the union already held a
    // cue, so the write was skipped, while the one catalog whose row
    // lacked it kept a row with nothing on it (see writesMergedCues in
    // cleanup_group_change.cpp). Filled by collapseCatalogRows(); empty
    // on a row that genuinely has no cues, and on anything that was
    // never collapsed, where Track::cues IS the row's own set.
    std::vector<CuePoint> cues;
    // This row's own analysis file (Track::analysisFile) and tempo
    // (Track::bpm), as its catalog holds them: Metadata Backup keeps each
    // library's beat grid and waveforms (#149), and the folded Track
    // carries only the first row's. Filled by collapseCatalogRows().
    std::string analysisFile;
    double bpm = 0.0;
    // Track::cueTimelineShiftMs of this row, which its cues carry.
    double cueTimelineShiftMs = 0.0;
    // This row's Track::cuesDamaged.
    bool cuesDamaged = false;
    // This row's Track::cueRateUnverified: folded, only the first row's is
    // the track's.
    bool cueRateUnverified = false;
    // This row's Track::rating and Track::comment, as its catalog holds
    // them: the folded Track carries the first row's that has one, and a
    // save that writes either into this catalog compares what it finds
    // there with this (#424). Filled by collapseCatalogRows(), from the
    // rows as handed to it.
    TrackAnnotation annotation;
    // This row's Track::key and Track::artworkPath, as its catalog holds
    // them: Clean Up gives OneLibrary's kept row what export.pdb's ends up
    // with (#464). Filled by collapseCatalogRows().
    std::string key;
    std::string artworkPath;
    // This row's own Track::genre, as its catalog holds it (#368): the
    // folded Track carries the first non-empty one. Filled by
    // collapseCatalogRows().
    std::string genre;
    // This row's own Track::myTags, as its catalog holds them (#369).
    // Filled by collapseCatalogRows().
    MyTags myTags;
};

// How old each field of a stored track is: the date of the stick its value was
// taken from. That a newer stick has it too leaves it as old as it is: a stick's
// date is its whole library's. In seconds since the epoch (#441).
struct StoredDates
{
    std::int64_t cues = 0;
    std::int64_t engineCues = 0;
    std::int64_t rating = 0;
    std::int64_t comment = 0;
    std::int64_t playCount = 0;
    // Kept beside the others in the store's own table (#368).
    std::int64_t genre = 0;
    static StoredDates all(std::int64_t at) { return {at, at, at, at, at, at}; }
    bool operator==(const StoredDates &) const = default;
};

// A track as read from either a rekordbox USB export or an Engine Library,
// normalized to a common shape. This is the shared intermediate
// representation the application layer's use cases operate on.
struct Track
{
    std::string sourceId;  // adapter-specific unique id (e.g. rekordbox track id, engine track id)
    // "rekordbox", "engine" or "onelibrary" -- which catalog this copy
    // was read from -- or "disk" for a file no catalog references at all.
    std::string format;

    // True for the "disk" case above: an audio file found on the stick
    // that no catalog mentions, built from its own tags rather than from
    // a database row (see application::findUnreferencedFiles). It has no
    // row, so sourceId is its path, and rating/comment/playCount are
    // always empty -- there is nowhere for them to have been stored.
    //
    // A bool rather than a `format == "disk"` test because two rules in
    // DuplicateCleanupPlanner turn on it and one of them ends in a file
    // being deleted: such a copy may only be the survivor when every
    // copy in the group is one too (keeping it over a catalogued copy
    // would leave that catalog pointing at a file we then deleted), and
    // "removing" it means deleting the file itself rather than dropping
    // a row. A misspelt format string would fail both silently.
    bool isUnreferenced = false;
    std::string title;
    std::string artist;
    std::string filename;
    std::string filePath;     // best-effort resolved absolute path to the audio file on disk, empty if unresolved
    std::string artworkPath;  // best-effort resolved path to a cover art image file, empty if unavailable
    // export.pdb's master_content_id and master_db_id of the row (#559),
    // with masterIdsRead set by the reader that read them. rekordbox gives
    // both to a track it exports from its collection; Seabass writes 0 for
    // a track it adds. Unread for every other catalog.
    std::uint32_t masterContentId = 0;
    std::uint32_t masterDbId = 0;
    bool masterIdsRead = false;
    // The analysis file this row names, exactly as its catalog spells it
    // ("/PIONEER/USBANLZ/P06D/0001F5E1/ANLZ0000.DAT"): export.pdb's
    // analyze_path, exportLibrary.db's content.analysisDataFilePath. Empty
    // for Engine and for a row that names none.
    //
    // For both rekordbox catalogs this file, not the catalog, is where a
    // player takes the track's cues from (a CDJ-3000X read it, an OMNIS-DUO
    // wrote it, 2026-10-01 to 03, issue #59), and a DeviceLibrary row and a OneLibrary row naming the same
    // file are therefore ONE cue source: writing one writes the other.
    std::string analysisFile;
    // The hot cue pads (1 to 8) OneLibrary's cue table holds a row on for
    // this track, which the analysis file may lack (#516). Filled by Sync
    // where it reads both rekordbox libraries (domain::notePadsInCueTables),
    // so a loop Sync moves off a hot cue's pad never lands on one of them,
    // as the pad menu's free pad rule (domain::firstFreePad) has it.
    std::vector<int> padsTakenElsewhere;
    // What the reader found comparing that file's two generations of cue
    // list (#60) while it read the track's cues: the legacy lists a
    // player of the XDJ-RX2's generation shows, the modern ones Seabass
    // reads first. The comparison the cue list audit makes
    // (infrastructure/rekordbox/cue_list_check.hpp), of the bytes already
    // read for the cues, so seabass-cli scan counts the files that
    // disagree without a second pass over them (domain::countCueLists).
    // NotChecked until the cues were read, and for a row naming no
    // analysis file; Unreadable when a file is missing or not an analysis
    // file, or a list in it cannot be decoded (the check reports those as
    // malformed), which is counted, never passed as agreeing.
    enum class CueListsCheck { NotChecked, Examined, Disagree, Unreadable };
    CueListsCheck cueLists = CueListsCheck::NotChecked;
    // The catalog holds cues for this track that could not be read (a
    // damaged cue list or blob): `cues` is empty or short for that reason,
    // not because the track has none. Nothing may be written over them, or
    // the row removed, on the strength of `cues` (#263).
    bool cuesDamaged = false;
    // The row names a file but its path could not be read, so filePath is
    // empty. No file may be deleted as unneeded while such a row exists.
    bool pathUnread = false;
    // The catalog holds a genre for this row that could not be read (#368):
    // Engine's genre field failed, or export.pdb's or OneLibrary's row names
    // a genre row that is not there. `genre` is empty for that reason, not
    // because the track has none: it never counts as agreeing, and nothing
    // may be ticked or written on the strength of it.
    bool genreUnread = false;
    // export.pdb's row names an artist, album or key row that could not be
    // read (#506), or its own title does not read (#508): that name is
    // empty for that reason, not because the track has none. A new row
    // made from this track would go without it.
    bool namesUnread = false;
    // Of those, the key: set beside namesUnread. A key empty for that
    // reason is no gap another copy may fill, where an unread artist says
    // nothing about the key.
    bool keyUnread = false;
    // export.pdb's row holds a comment that does not read (#508): `comment`
    // is empty for that reason. It never counts as agreeing or as cleared.
    bool commentUnread = false;
    // export.pdb's row names an artwork row that could not be read (#508):
    // `artworkPath` is empty for that reason, not because the track has no
    // cover. A new row made from this track would go without it, and its
    // cover is no gap another copy may fill.
    bool artworkUnread = false;
    // Engine's row links to a cover without naming this stick, and no cover
    // for the file was found in rekordbox's lists here (#644):
    // `artworkPath` is empty for that reason. The cover inside the audio
    // file is certain to be the song's.
    bool artworkElsewhere = false;
    // `artworkPath` is what this stick has under the number in an Engine
    // link that names it, and no list of rekordbox's has said that it is
    // the song's (#644). A player shows it, and so do the pages. Never
    // copied: it may be another song's since a newer export, and a copy no
    // longer tells.
    bool artworkByNumber = false;
    // Set by collapseCatalogRows(): another row spells this path differently,
    // and whether both mean one file could not be told. Neither may be
    // removed as a copy of the other.
    bool spellingUnsure = false;
    // Set by collapseCatalogRows(): one of this file's rows spells a path that
    // opens nothing. Kept in a clean-up, the file would hand that row the
    // playlists of the copies removed.
    bool spellingMissing = false;
    // Set by collapseCatalogRows() on a file with an export.pdb row and a
    // OneLibrary row (the first of each): whether the two name one analysis
    // file, by the writers' key for it, and are so one cue source (#466).
    // nullopt when that could not be told (a row names no file), and for
    // a file without both rows.
    std::optional<bool> pioneerRowsShareAnalysisFile;
    // The analysis file the row names for its cues (.EXT) is not there: no
    // cues to read, and none can be written.
    bool cueFileMissing = false;
    // Non-empty (e.g. "TIDAL") if this track is a streaming-service link
    // rather than a local file, Engine only, set via a raw-SQL read of
    // Track.streamingSource (libdjinterop's public API doesn't expose
    // it). filePath is never meaningfully resolvable for these: it
    // points at a streaming-cache path on the computer that manages
    // playback, never at anything present on the stick itself. Callers
    // must never treat a track with this set as a real local file.
    // Never play it, merge it, sync it, or clean it up.
    std::string streamingSource;
    std::uint64_t fileSizeBytes = 0;  // best-effort size of the file at filePath on disk, 0 if unresolved/unreadable
    // The file's size as the catalog recorded it (export.pdb file_size,
    // Engine Track.fileBytes), 0 when it records none. Unlike
    // fileSizeBytes it survives the file being gone, which is when it is
    // needed: DuplicateTrackFinder pairs two rows of one title whose
    // lengths are unknown only when these agree to the byte.
    std::uint64_t catalogFileBytes = 0;
    int bitrate = 0;  // kbps, 0 if unknown, used as the primary "which copy is higher quality" signal
    double durationSeconds = 0.0;

    // True when durationSeconds was not read but computed from bitrate
    // and stream size -- application::FileMetadata's own flag, carried
    // into the domain because the decision that needs it is here.
    // DuplicateTrackFinder groups on duration within a 2-second
    // tolerance and a guess can be seconds out, so a group holding an
    // estimate might not be one track at all; DuplicateCleanupPlanner
    // therefore proposes no file deletion at all from such a group.
    // Catalog rows carry a stored length and leave this false.
    bool durationIsEstimated = false;
    // True when durationSeconds was not in the catalog but filled in
    // afterwards, from a probe of the audio file or from the stick's
    // duration cache (which only ever holds probed lengths): see
    // application::fillMissingDurations. Such a length arrives at a
    // different stage of a staged read depending on what the cache knew,
    // so the library fingerprint leaves it out of a track's identity
    // (trackIdentityHash) and a track reads the same at every stage.
    // Catalog rows leave this false.
    bool durationIsProbed = false;
    double bpm = 0.0;
    std::string key;  // human-readable, e.g. "Fm" or "F#m", empty if unknown
    std::vector<CuePoint> cues;
    // In a backup: what Engine alone has (domain::splitCues, #280, #282).
    std::vector<CuePoint> engineCues;
    // The .DAT's own (legacy) cue list, read with `cues` from the same pair
    // of analysis files (rekordbox and OneLibrary rows). Metadata Backup
    // keeps it beside `cues`, so a restore of a set whose .EXT is lost can
    // tell a hot cue the DJ moved since from rekordbox's own offset between
    // the two files (#377). Nothing: not read, or a backup that did not
    // keep it.
    std::optional<std::vector<CuePoint>> datCues;
    // The analysis file datCues was read from, as its catalog spells it:
    // a list is only ever held against that file (#377).
    std::string datCuesFile;
    // True for an Engine row whose catalog records no sample rate (the
    // player has not analysed it): its cues are stored as sample offsets,
    // so their times are at the reader's 44.1 kHz guess, or at the rate
    // its file gave when the reader could ask it. Either way the catalog
    // alone does not fix them, so the library fingerprint takes such a
    // track's cue count and kinds, never its positions, and reads the
    // same with or without the file. Every other row leaves this false.
    bool cueRateUnverified = false;
    // What the Engine reader added to every cue position of this row to
    // put it on rekordbox's timeline (#50, domain::Mp3LeadIn): 0 for
    // every other row and with the correction off. The library
    // fingerprint takes it back off, so a fingerprint reads the same
    // whether or not the reader could see the audio file, and the same
    // as before the correction existed.
    double cueTimelineShiftMs = 0.0;
    // An Engine row with cues that carries the mark of Engine's rekordbox
    // import (thirdPartySourceId = 1): its cues are stored on rekordbox's
    // timeline, not Engine's, so the reader added nothing to them
    // (cueTimelineShiftMs 0) and they need no taking back to rekordbox.
    // The metadata store records such cues as on rekordbox's timeline
    // (storedEngineCueShiftMs unset), so a restore to Engine has the
    // writer take the file's shift off and one to rekordbox writes them as
    // they are. False for every other row.
    bool engineCuesOnRekordboxTimeline = false;
    // What the Engine cue writer takes off a position written to this row:
    // the file's lead-in shift as the reader found it (#50), 0 when it
    // could not tell or the file is not an MP3. The same as
    // cueTimelineShiftMs on every row but one with
    // engineCuesOnRekordboxTimeline, where the reader added nothing and
    // the writer still takes the file's shift off. The planners predict
    // what Engine ends up with by it (translateCuesForEngine()). Set by
    // the Engine reader on rows with cues only, since asking costs a read
    // of the file's start per MP3: on a row without cues it is 0, as
    // cueTimelineShiftMs always is there, so a planner predicts no shift
    // for cues written onto such a row though the writer takes the file's
    // off (one in an MP3's first ~52 ms may then be planned as a main cue
    // the writer leaves out). 0 on every other track.
    double engineCueWriteShiftMs = 0.0;
    // A track read from the metadata store (MetadataStore::readAll):
    // when its cues were taken in from an Engine catalog, the
    // cueTimelineShiftMs they were read with, so the Engine position of
    // a cue is positionMs minus this; 0 for cues the store took in
    // before it recorded the shift, which are Engine's positions as
    // stored. Nothing when the cues came from any other catalog, or from
    // an Engine row with engineCuesOnRekordboxTimeline: on rekordbox's
    // timeline already. Unset on every track a catalog
    // reader returns.
    std::optional<double> storedEngineCueShiftMs;

    // Normalized to 0-5 stars (Engine's own 0-100 scale is divided down by
    // readers before this is set), nullopt when unrated rather than 0 --
    // both formats use "no rating stored" and "explicitly rated at 0
    // stars" interchangeably at the storage level, and nullopt is the
    // more useful distinction for statistics ("how many tracks has this
    // DJ actually rated" vs. "how many are literally 0 stars").
    std::optional<int> rating;
    std::string comment;  // the DJ's own free-text comment field, empty if none
    // Album title, empty if the format did not record one or the track
    // has none. Held in a normalized table in both formats -- rekordbox's
    // export.pdb keeps an album_row per title with track rows carrying an
    // album_id, Engine stores it on the track -- so a reader has to
    // resolve it rather than read it off the row.
    std::string album;
    // The album's own artist, empty if it has none or the format records
    // none (Engine). Only told apart by it: two albums of one name (#554).
    std::string albumArtist;
    // Genre, empty if the format records none for the track (#368).
    // Every "none" of a format reads as empty: export.pdb genre_id 0 or
    // a genre row with an empty name, OneLibrary NULL genre_id, Engine
    // NULL or an empty text. One text, however many genres it names.
    // Read from the metadata store, the genre backed up: "" one backed up
    // as none, and genreUnread where no genre was backed up at all (every
    // backup made before genres were kept), which is not known, not none.
    std::string genre;
    // rekordbox's My Tags on the track (#369): exportExt.pdb's for a
    // "rekordbox" row, exportLibrary.db's for a "onelibrary" one. Folded by
    // collapseCatalogRows(), where rows that differ leave them unread.
    MyTags myTags;

    // Every row that points at this same file, in each format that has
    // one, this row included -- set by
    // application::collapseCatalogRows(), empty on anything that has not
    // been through it (every reader leaves it so, and an unreferenced
    // file has no rows in any format).
    //
    // DeviceLibrary (export.pdb), OneLibrary (exportLibrary.db) and
    // Engine (m.db) are not three libraries. They are ONE library
    // written three times, for three hardware products, and they are
    // meant to hold the same tracks; keeping them that way is what this
    // whole project is for. So a track appearing in all three is not
    // duplication, it is the normal, correct state -- what duplicates is
    // a FILE, when a re-export writes the same recording to disk again
    // and every format then lists both.
    //
    // Code that treats a row as a copy therefore sees one file as three
    // duplicates of itself. On a real stick that is 4369 rows for 1564
    // files, 1451 of them written in more than one format.
    //
    // The corollary is the other half of this field: removing a copy
    // means removing its row from every format listed here, because they
    // are supposed to keep saying the same thing. Leaving one behind
    // does not just orphan a row, it makes the formats disagree.
    std::vector<CatalogRowRef> catalogRows;

    // Every playlist this track belongs to. Best-effort: populated where
    // the reader supports it, empty otherwise.
    std::vector<PlaylistMembership> playlists;

    // Engagement signals used to prioritize which tracks are worth setting
    // cue points on. The two formats track different things, rekordbox
    // keeps a running play count, Engine (via libdjinterop) only exposes
    // the timestamp of the most recent play, so both are optional and
    // independent; a given Track will typically have at most one set,
    // depending on which format it came from.
    std::optional<int> playCount;
    std::optional<std::chrono::system_clock::time_point> lastPlayedAt;

    // When the authored fields above were last written, in seconds since
    // the epoch, 0 when the source cannot say.
    //
    // The last step of domain::metadata_merge's rule needs to know which
    // of two disagreeing copies is the more recent, and no catalog
    // records a per-track edit time. What a source can offer is the
    // granularity it actually has: the local metadata store knows
    // exactly, per row, because it wrote the row; a stick knows only
    // when its catalog files were last written, which is per stick.
    // Coarse but honest beats precise and invented. 0 never wins a
    // comparison, so a source that does not set this cannot overwrite
    // anything on the strength of a date it does not have.
    std::int64_t metadataModifiedAt = 0;
    // The same for each field, where they are not all of that age (#441).
    // Set by the metadata store only.
    std::optional<StoredDates> storedDates;
    StoredDates datesOfFields() const { return storedDates.value_or(StoredDates::all(metadataModifiedAt)); }
};

}  // namespace seabass::domain
