// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::rekordbox
{

// Mutates a rekordbox export.pdb file's row-presence bits and select
// fixed-size row fields -- see specs/rekordbox_pdb.ksy for the format.
//
// Clearing a row's presence bit is the format's own real deletion
// mechanism, not a workaround: the spec's own doc comment on that bit
// says "Will be false if the row has been deleted." Rows are never
// moved or reflowed on delete (the spec describes real deletions
// leaving heap "gaps"), so every edit here is a precise, bounded
// overwrite of a handful of already-existing bytes -- never a
// structural change to the file.
//
// All edits happen against an in-memory copy of the file, read once at
// construction; the real file on disk is never opened for writing at
// all until commit(), which writes the edited copy to a temp file next
// to the original and atomically renames it into place. If commit() is
// never called (an exception, a caller deciding to abort, a crash), the
// original file is completely untouched.
//
// Hardening beyond the core edit path:
//  - the constructor rejects a file that doesn't even look like a real
//    export.pdb (implausible len_page/num_tables) before trusting any
//    offset computed from it;
//  - every byte read/written goes through little_endian.hpp's
//    bounds-checked accessors, so a corrupt/truncated file fails with a
//    clear exception instead of undefined behavior;
//  - commit() refuses (leaving the real file untouched) if the file on
//    disk has changed size or mtime since construction -- something
//    else touched it in the meantime, so our in-memory copy is stale;
//  - commit() re-parses the fully edited buffer with the real parser
//    before ever writing it anywhere, refusing if that throws -- a bug
//    in this class should never reach disk;
//  - the temp file is fsync()'d (FlushFileBuffers on Windows) before
//    the rename, so the edit is actually durable on the physical medium
//    the moment commit() returns true, not just sitting in a write-back
//    cache a pulled USB stick could lose.
// appendPlaylistEntries() or removePlaylistEntries() could not place the
// playlist's rows the way rekordbox would; nothing was changed.
class PdbPageFull : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Why a track's `what` ("path" or "file name") of `length` characters
// cannot replace one export.pdb stores in exactly `capacity`: the sentence
// setTrackFilePath() refuses with, for a caller that asks first.
std::string trackPathLengthRefusal(const std::string &what, size_t length, size_t capacity);

// The table of an exportExt.pdb saying which track has which My Tag is not
// as every one seen: nothing of it may be changed.
class TagLinksUnknown : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class PdbRowWriter
{
public:
    // exportExt.pdb is the same container with a different table-type
    // enum and its rows parsed through body_ext() rather than body().
    // The kaitai parser takes that as a construction flag, so every
    // parse this class makes has to agree with the file it opened;
    // getting it wrong does not fail loudly, it simply finds no rows.
    enum class Format
    {
        Export,     // export.pdb
        ExportExt,  // exportExt.pdb: My Tags and their categories
    };

    explicit PdbRowWriter(std::string pdbPath, Format format = Format::Export);

    // True if a present track row with this id exists.
    bool trackExists(uint32_t trackId) const;

    // Clears the presence bit for the track row with this id in the
    // tracks table. Returns false if no such (present) row is found.
    bool removeTrack(uint32_t trackId);
    // The same for several, in one walk of the table. Returns the ids
    // whose row went.
    std::set<uint32_t> removeTracks(const std::set<uint32_t> &trackIds);

    // Overwrites an existing playlist_entry row's track_id field in
    // place, leaving its entry_index/playlist_id untouched. Returns
    // false if no (playlistId, oldTrackId) row is found.
    bool repointPlaylistEntry(uint32_t playlistId, uint32_t oldTrackId, uint32_t newTrackId);

    // Copies key/tempo/artwork_id directly from donorTrackId's row onto
    // targetTrackId's row, for whichever of copyKey/copyTempo/
    // copyArtwork is true, each only where the target's field is 0 at
    // this moment and the donor's is not -- used to fill in a Clean Up
    // survivor's missing bpm/key/artwork from another copy in its
    // duplicate group (see domain::DuplicateCleanupPlan). Returns how many
    // fields were actually copied; with none, nothing is marked edited.
    // Throws if either track id doesn't exist.
    size_t copyTrackFieldsIfMissing(uint32_t donorTrackId, uint32_t targetTrackId, bool copyKey, bool copyTempo,
                                     bool copyArtwork);

    // Overwrites a track row's rating (0 to 5 stars) in place. One
    // byte, already present in every track row, so this is a bounded
    // field overwrite like copyTrackFieldsIfMissing rather than
    // anything structural. Returns false if no track with this id
    // exists; throws if the rating is outside 0..5.
    bool setTrackRating(uint32_t trackId, int rating);
    // The rating byte setTrackRating() writes, as the row holds it now
    // (0 to 5 in a sound file, 0 for none); nothing when no track row has
    // this id.
    std::optional<int> trackRating(uint32_t trackId) const;

    // Overwrites a track row's play count in place: a u2 in the row's
    // fixed part, the same one-field overwrite as setTrackRating. Clamped
    // to the field's 0..65535 rather than wrapped, so a large merged count
    // reads as large rather than as small. Returns false if no track row
    // with this id exists.
    bool setTrackPlayCount(uint32_t trackId, int playCount);

    // A track row's tempo and key from a new analysis of its audio
    // (Browse's Analyse again): tempo (BPM, stored times 100) always; the
    // key only into a row that names none (key_id 0), as the id of the
    // keys-table row spelled exactly `keyWhereNone`, made the way
    // addTrack() makes one where there is none. A key the row has is
    // somebody's (rekordbox's analysis, the DJ's) and is never replaced.
    // Two u4 fields every row has, overwritten in place. All or nothing: a
    // key row that cannot be placed leaves the buffer as it was. Returns
    // false when no present track row has this id; `keyWritten` (may be
    // null) says whether the key went in. Throws std::invalid_argument for
    // a tempo the field cannot hold (as newTrackRefusal() refuses one) or
    // a key that is not storable text, and what addRow() throws when the
    // keys table cannot take a row.
    bool setTrackTempoAndKey(uint32_t trackId, double bpm, const std::string &keyWhereNone, bool *keyWritten = nullptr);

    // A track row's tempo (hundredths of a BPM) and key id exactly as
    // stored, and the name of the keys row that id names (nullopt for id
    // 0, or an id no present keys row has), for keeping them before
    // Analyse again replaces them; nullopt when no present track row has
    // this id.
    struct TrackTempoAndKeyId
    {
        uint32_t tempo = 0;
        uint32_t keyId = 0;
        std::optional<std::string> keyName;
    };
    std::optional<TrackTempoAndKeyId> trackTempoAndKeyId(uint32_t trackId) const;
    // A kept tempo and key put back (Restore original analysis): the
    // tempo as stored, and the key left as the row has it, set to none
    // (id 0), or set by its name, through the keys row spelled exactly so,
    // made where there is none, as setTrackTempoAndKey() makes one. Never
    // by a kept id: after a new export the same id can name another key.
    struct TrackTempoAndKeyPutBack
    {
        enum class Key { Leave, None, Named };
        uint32_t tempo = 0;
        Key key = Key::Leave;
        std::string keyName;
    };
    // Throws what putBackTrackTempoAndKey() would throw for `values` before
    // it touches the buffer (a name that is empty or not storable text),
    // writing nothing: for a caller that asks every question before its
    // first write.
    void checkTrackTempoAndKeyPutBack(const TrackTempoAndKeyPutBack &values) const;
    // Overwrites the row's tempo and key in place; nothing else on the
    // row changes. All or nothing: a keys row that cannot be placed leaves
    // the buffer as it was, and throws what addRow() throws. Returns false
    // when no present track row has this id.
    bool putBackTrackTempoAndKey(uint32_t trackId, const TrackTempoAndKeyPutBack &values);

    // A track row's genre (#370): genre_id set to the genres row spelled
    // exactly `genre`, made where there is none the way addTrack() makes
    // one; an empty genre is none (id 0). A row of another spelling, case
    // aside, is not reused, and a genres row no track names any more stays.
    // One u4 overwritten in place. All or nothing: a genres row that cannot
    // be placed leaves the buffer as it was, and throws what addRow()
    // throws. Returns false when no present track row has this id. Throws
    // std::invalid_argument for a genre that is not storable text.
    bool setTrackGenre(uint32_t trackId, const std::string &genre);

    // A track's free-text fields, to be written into the row's existing
    // device_sql_string spans in place -- see overwriteTrackText()'s own
    // doc comment for how each is fit into its field's fixed byte budget.
    struct TrackTextOverride
    {
        std::string title;
        std::string comment;
        std::string filename;
        std::string filePath;
    };

    // Overwrites title/comment/filename/file_path on the track row with
    // this id, each re-encoded into the *exact* on-disk byte span its
    // current value already occupies: the containing device_sql_string's
    // own length/kind header is never touched, so (like every other edit
    // in this class) the row is never resized or reflowed. Text longer
    // than the available span is truncated to fit; shorter text is
    // right-padded with ASCII spaces. All four fields are always
    // overwritten -- pass a field's current value if you don't want it
    // to change. Returns false if no track with this id exists.
    bool overwriteTrackText(uint32_t trackId, const TrackTextOverride &text);

    // How much text the row's filename and file_path fields hold, in
    // ASCII characters: the only length setTrackFilePath() writes, since a
    // field keeps the span its current value takes. nullopt when there is
    // no such row, or when either field cannot be written at all (its slot
    // is unused, or its string leaves the page).
    struct TrackPathCapacity
    {
        size_t filename = 0;
        size_t filePath = 0;
    };
    std::optional<TrackPathCapacity> trackPathCapacity(uint32_t trackId) const;

    // Points the row at another file on the stick (#103): filename and
    // file_path overwritten in place, like overwriteTrackText(), and
    // nothing else on the row. Unlike that call this writes each value
    // EXACTLY or not at all. Cut short, a path names a file that is not
    // there, which is the fault a relink exists to repair; padded with the
    // spaces that call uses to fill a span, it names a file whose name
    // ends in spaces, which a player or rekordbox may look for as spelled.
    // Seabass's own readers trim the padding, so nothing here would show
    // it. Refused, with *refusal saying why and nothing written, when
    // either value is not plain ASCII or is not exactly as long as its
    // field holds. Returns false, and no refusal, when no track with this
    // id exists. `refusal` is required: the reason is what the page shows.
    bool setTrackFilePath(uint32_t trackId, const std::string &filename, const std::string &filePath,
                          std::string *refusal);

    // Points the row at other analysis files (#551): analyze_path
    // overwritten in place, exactly or not at all, as setTrackFilePath()
    // writes a path. Every analysis path a Seabass or rekordbox export
    // writes, "/PIONEER/USBANLZ/Pxxx/xxxxxxxx/ANLZnnnn.DAT", has one
    // length, so a move between folders always fits. Refused, with
    // *refusal saying why and nothing written, for a value that is not
    // plain ASCII or not exactly as long as the field. Returns false, and
    // no refusal, when no track with this id exists.
    bool setTrackAnalyzePath(uint32_t trackId, const std::string &analyzePath, std::string *refusal);
    // How long an analysis path the track's row takes when written in place
    // (setTrackAnalyzePath() takes exactly that length); nothing when it has
    // no such row, or its field cannot be written in place.
    std::optional<std::size_t> trackAnalyzePathCapacity(uint32_t trackId);

    // How long a comment the row can take (#105, #108), in UTF-16 code
    // units: one per character, two for a character outside the Basic
    // Multilingual Plane (most emoji). setTrackComment() rebuilds the row
    // around the comment and moves it when it outgrows its place, so this
    // is what the row can take wherever it can go: where it is, elsewhere
    // on its page, or on a new page of the track table, whichever holds
    // the most. Counted as UTF-16, the widest encoding, so plain ASCII of
    // that length fits too; `utf16` is always true, any text is taken.
    // nullopt when there is no such row, or the row is not laid out the
    // way rekordbox lays out a track row (see setTrackComment()).
    struct TrackCommentCapacity
    {
        size_t units = 0;
        bool utf16 = false;
    };
    std::optional<TrackCommentCapacity> trackCommentCapacity(uint32_t trackId) const;

    // Every present track row's id, its file_path as export.pdb spells it
    // (padding trimmed) and its comment's room (as trackCommentCapacity()),
    // in one parse: for a caller that matches paths by its own rule, such
    // as one that folds letter case the way FAT and exFAT do.
    struct TrackPathRow
    {
        uint32_t id = 0;
        std::string filePath;
        std::optional<TrackCommentCapacity> comment;
        // The comment it holds, padding trimmed.
        std::string commentText;
        // The rating byte as trackRating() reads it, from the same walk:
        // asking trackRating() per row walks the table again each time.
        int ratingByte = 0;
        // The genre its genre_id names, as the reader reads it (#370): empty
        // for id 0; empty and not readable for an id no present genres row has,
        // and for every row, id 0 too, when the genres table cannot be read.
        std::string genre;
        bool genreReadable = true;
    };
    std::vector<TrackPathRow> trackPathRows() const;

    // Why `comment` (UTF-8) cannot go into a field of `capacity`, or empty
    // when it can: not valid UTF-8, a character an ASCII field cannot
    // hold, or longer than the field. The one rule setTrackComment()
    // writes by, for a caller that asks first.
    static std::string trackCommentRefusal(const std::string &comment, const TrackCommentCapacity &capacity);

    // The DJ's comment on a track row (#105, #108), at its own length,
    // never padded. The row is built again around it: its header with the
    // string offsets moved, and its strings in slot order as rekordbox lays
    // them out, each byte as it was but the comment's, which is encoded as
    // rekordbox encodes a string (short ASCII up to 126 characters, long
    // ASCII, or UTF-16). A row that fits where it is, up to the next row,
    // is written over itself. A row that does not is moved as rekordbox
    // moves one: the old row marked deleted, the new one written with the
    // room rekordbox leaves after a track row, on its own page when that
    // has the room, else on the track table's last page or a new one.
    // Players and Seabass find a row by its id, never by where it is.
    // The row is read back with every string before this returns; one
    // that does not read back as written puts everything back and throws.
    // Refused, with *refusal saying why and nothing written, by
    // trackCommentRefusal()'s rule against trackCommentCapacity(), for a
    // row not laid out the way rekordbox lays one out, and when the row has
    // to move and the track table cannot take a new page. Returns false,
    // and no refusal, when no track with this id exists. `refusal` is
    // required.
    bool setTrackComment(uint32_t trackId, const std::string &comment, std::string *refusal);

    // The track row's other free-text slots. Kept apart from
    // TrackTextOverride because those four are the ones a caller
    // normally wants to set, while these exist only to be emptied --
    // adding them to that struct would silently blank them for every
    // existing caller.
    //
    // mix_name in particular held "Extended Mix", "Original Mix" and the
    // like on every track of a real 1,161-track export that had been
    // through every other scrub in this class.
    struct TrackExtraTextOverride
    {
        std::string isrc;
        std::string texter;
        std::string message;
        std::string mixName;
    };

    // Same byte-length-preserving overwrite as overwriteTrackText(), on
    // ofs_strings slots 0, 1, 5 and 12. Returns false if no track with
    // this id exists.
    bool overwriteTrackExtraText(uint32_t trackId, const TrackExtraTextOverride &text);

    // The texts of trackTexts() that are not what rekordbox writes there: the
    // path of an analysis file becomes RemovedAnalysisPath, any other is
    // emptied (#613). A track's own path is overwriteTrackText()'s. Returns
    // how many were changed; `rowsLeftAlone` counts those that could not be
    // read or written, and still say what they said.
    int overwriteOtherTrackTexts(int *rowsLeftAlone);

    // Zeroes every byte of every data page that no *present* row
    // occupies, and returns how many bytes that was.
    //
    // Overwriting a row leaves the old bytes where they were: rekordbox
    // marks the row not-present and writes the new one elsewhere in the
    // page, so a pdb carries the text of everything it has ever held. On
    // a real 1,161-track export one title appeared eleven times where
    // three would do, and 1,255 readable fragments of the real library
    // survived a scrub that had correctly rewritten every live row.
    //
    // Nothing reads this space -- it is free by the format's own
    // accounting -- so clearing it costs nothing and is the only way to
    // stop a copied pdb carrying its history. Call it after every edit:
    // it works from where rows are now, so anything written afterwards
    // would be missed.
    //
    // Bounds come from the format rather than from guesswork: the heap
    // starts at the page's heap_pos and ends where the row-index groups
    // begin (every group but the last takes 0x24 bytes from the end of
    // the page, the last only its flag words and the slots the page has
    // allocated), and a row's extent runs
    // to the next row's start. That last part is an upper bound rather
    // than the true length, so this under-clears rather than over-clears
    // -- it can leave a few bytes of a dead row's tail inside a live
    // row's extent, and can never truncate a live row.
    int zeroUnusedSpace();

    // Overwrites an artist_row's name field the same way (near/far
    // offset per specs/rekordbox_pdb.ksy's artist_row -- see the .cpp).
    // Returns false if no artist with this id exists.
    bool overwriteArtistName(uint32_t artistId, const std::string &text);

    // Overwrites a playlist_tree_row's name field the same way. Returns
    // false if no playlist/folder with this id exists.
    bool overwritePlaylistName(uint32_t playlistId, const std::string &text);

    // The pdb's other name tables. Tracks, artists and playlists have a
    // method each above because a caller picks which one by id; these
    // three have no such caller -- every row in them is a name and every
    // one of them has to go -- so one method covers all three.
    //
    // They existed unscrubbed for as long as this writer has: a rekordbox
    // export anonymized by every method above still shipped the album
    // title, genre and record label of all 1,161 tracks, because nothing
    // here could reach them and the reader-based checks only ever sampled
    // title, artist and path. Found by the byte sweep in
    // anonymization_byte_sweep.hpp.
    //
    // Keys, colours, histories and artworks only with a `keep` (#598): "Am" and "Red" say
    // nothing about whose library this is, a colour renamed in rekordbox
    // or a word typed as a key does.
    enum class NameTable
    {
        Genres,
        Albums,
        Labels,
        Artists,
        Playlists,
        Keys,
        Colours,
        Histories,
        Artworks,  // a row's name is the path of its picture
    };

    // Every My Tag and tag category name in an exportExt.pdb, replaced
    // with placeholder(index), byte length preserved like the rest.
    // Returns how many rows were rewritten; refuses (returns 0) on a
    // writer opened as Format::Export, since the rows it would look for
    // cannot be there.
    //
    // Categories and tags are rewritten alike and the caller cannot tell
    // them apart from the index. That is deliberate: which of the two a
    // row is says nothing a fixture needs, and a placeholder that
    // announced "CATEGORY" would leak the structure it was hiding.
    // `rowsLeftAlone` receives the number of present tag rows this could
    // NOT rewrite -- an offset that leaves its page, a field with no
    // capacity, a placeholder the field cannot represent.
    //
    // Required, with no default, and that is the point. A row skipped
    // here keeps the name it already had, and in an anonymiser that is a
    // My Tag a DJ typed; the return value counts rows REWRITTEN, so 27
    // of 28 reads as a positive number while one real name goes out with
    // the export. A comment telling callers to look at it is a note, not
    // a guarantee (docs/write-path-rules.md), and it had already failed
    // to be one: tools/anonymize_export_ext.cpp took the default, said
    // "rewrote N tag name(s)", and regenerated the committed fixture
    // with whatever it could not touch left in.
    //
    // Taking it away means every caller has to decide, and a new one
    // cannot fail to by doing nothing.
    int overwriteAllTagNames(const std::function<std::string(size_t index)> &placeholder, int *rowsLeftAlone);

    // Puts `number` in place of the number of the rekordbox database the
    // tags are of (tagDatabaseNumberPlaces(), #563). False when a row may
    // hold one where it is not known, or this is not an exportExt.pdb: the
    // file is then not to be passed on.
    bool overwriteTagDatabaseNumber(std::uint32_t number);

    // Replaces the name in every present row of `table` with
    // placeholder(index), and returns how many rows were rewritten.
    // Like the overwrites above this preserves each field's on-disk byte
    // length, so a placeholder longer than the name it replaces is
    // truncated to fit.
    //
    // `rowsLeftAlone` is set to how many present rows it did NOT rewrite,
    // for the reasons overwriteAllTagNames() gives -- a name offset that
    // leaves its page, a field with no capacity, a placeholder the field
    // cannot represent -- and it is required for the reason given there.
    // Each of those rows keeps its real album, genre, label, artist or
    // playlist name. The bound that skips the first of them was added
    // here without it, so a row it refused went into the export real and
    // was counted nowhere; the anonymizer's own report said nothing, and
    // only the verifier's byte sweep, if it knew the name, could object.
    int overwriteAllNames(NameTable table, const std::function<std::string(size_t index)> &placeholder,
                          int *rowsLeftAlone);

    // The same for the Keys, the Colours or the Histories only, except that
    // a row whose name `keep` takes stays as it is and is not among
    // `rowsLeftAlone`. One whose name does not read is, and is not written.
    int overwriteOtherNames(NameTable table, const std::function<bool(const std::string &name)> &keep,
                            const std::function<std::string(size_t index)> &placeholder, int *rowsLeftAlone);

    // Puts each present track's own id in place of the number it has in
    // rekordbox's own database (masterContentId), and NeutralDatabaseNumber
    // in place of that database's: both are the same in every export of one
    // library. A 0 stays: Seabass added that track. Returns how many tracks
    // were changed.
    int overwriteTrackLibraryNumbers();

    // Empties the third text of the rows of the table of exports, as it is
    // in every export looked at (exportRecordTexts()), and returns how many
    // held one. `rowsLeftAlone` receives how many rows are of another shape,
    // where it is not known what they hold.
    int emptyExportRecordTexts(int *rowsLeftAlone);

    // For every playlist_entry row currently pointing at oldTrackId:
    // if that same playlist already has an entry for newTrackId,
    // removes the oldTrackId entry (avoids a duplicate); otherwise
    // repoints it to newTrackId in place, so the playlist keeps its
    // membership/position instead of silently losing the track. Walks
    // every playlist_entries page exactly once. Returns the number of
    // rows affected.
    size_t reassignPlaylistMemberships(uint32_t oldTrackId, uint32_t newTrackId);

    // Format::ExportExt: the tracks that have a My Tag, by export.pdb's ids.
    // Throws TagLinksUnknown.
    std::set<uint32_t> taggedTracks() const;
    // Format::ExportExt: each first track's My Tags go to the second, one
    // pair after the other, so a track may be given tags and pass them on. A
    // tag the second has already is taken out, as rekordbox takes one out, and
    // so is every tag of a track without a second: that one is deleted. Every
    // row stays where it is, no page is added. Returns the number of
    // rows changed. Throws TagLinksUnknown, with nothing changed.
    size_t moveTagLinks(const std::vector<std::pair<uint32_t, std::optional<uint32_t>>> &moves);

    // Takes trackId out of playlistId: clears the presence bit of every
    // playlist_entry row of that pair, with rekordbox's deletion
    // bookkeeping. The other entries keep their entry_index, leaving a
    // gap; removePlaylistEntries() is how rekordbox takes a track out of
    // a playlist. Returns how many rows were cleared (0 when the track
    // was not in the playlist).
    size_t removePlaylistEntry(uint32_t playlistId, uint32_t trackId);

    // Takes trackIds out of playlistId the way rekordbox does (#62's
    // reference export): every entry of the playlist is deleted and the
    // ones staying are added again in their order, entry_index 1 on, so
    // the numbering stays contiguous. The deleted rows' pages are listed
    // on the table's index page (see commit()). Needs room for the
    // survivors like appendPlaylistEntries(), and throws PdbPageFull
    // without changing anything when there is none. A playlist this writer
    // has written anew since its last commit() keeps those rows: they are
    // changed where they are, and no room is needed (#599). Returns how
    // many entries went (0 when none of the tracks was in the playlist,
    // nothing written).
    size_t removePlaylistEntries(uint32_t playlistId, const std::set<uint32_t> &trackIds);

    // Adds trackIds to the end of playlistId (#62): one playlist_entry row
    // each, entry_index continuing from the playlist's highest, laid out
    // the way rekordbox itself appends, measured on four rekordbox-written
    // exports and a reference export made for this (issue #62's comments):
    //  - the row goes at heap offset used_size; offsets are row index * 12
    //    and the heap is never compacted;
    //  - its offset takes the next index slot, a new group of sixteen
    //    starting with zeroed present and transaction flags;
    //  - num_row_offsets and num_rows grow by one, used_size by 12, and
    //    free_size shrinks by 12 + 2 (+ 4 for a new group): free_size is
    //    len_page - 40 - used_size - (groups * 4 + num_row_offsets * 2);
    //  - one transaction per row, so the page ends naming the last row
    //    added: transaction (1, that row), its transaction flag the only
    //    one set;
    //  - rows that do not all fit on the table's last page go on a new
    //    page, all of them: the table's empty_candidate page becomes the
    //    last page and points at next_unused_page, which becomes the new
    //    candidate, and next_unused_page moves one on. A candidate past
    //    the end of the file grows it;
    //  - the page's sequence and the header's, as commit() always does.
    // Throws PdbPageFull, changing nothing, when the last page does not
    // lead to the empty candidate or the candidate is not an empty page.
    // A track already in the playlist is not added twice. Returns how
    // many rows were added.
    size_t appendPlaylistEntries(uint32_t playlistId, const std::vector<uint32_t> &trackIds);

    // One track to add to export.pdb (the track import): a file that is
    // on the stick already and that no track row names.
    struct NewTrack
    {
        // As export.pdb spells it, from the stick's root:
        // "/Contents/Artist/Album/track.mp3". Its extension decides the
        // row's file type. That the file is there is the caller's to
        // know: this class sees export.pdb, not the stick.
        std::string pathOnStick;
        // Never empty: rekordbox itself titles an untagged file by its
        // name, and so must the caller.
        std::string title;
        // Each empty where the file says nothing; the row then names no
        // lookup row for it. `key` goes in as it is spelled.
        std::string artist;
        std::string album;
        std::string albumArtist;
        std::string genre;
        std::string label;
        std::string remixer;
        std::string composer;
        std::string key;
        std::string comment;
        // "/PIONEER/USBANLZ/P01E/00009ECC/ANLZ0000.DAT" and
        // "/PIONEER/Artwork/00001/a7.jpg"; empty: the track has none.
        std::string analyzePath;
        std::string artworkPath;
        double bpm = 0.0;
        int durationSeconds = 0;
        int trackNumber = 0;
        int discNumber = 0;
        int year = 0;
        // kbit/s as rekordbox writes it: 0 for FLAC.
        int bitrate = 0;
        int sampleDepth = 0;
        int sampleRateHz = 0;
        std::uint64_t fileSizeBytes = 0;
        // The day of the import, "YYYY-MM-DD".
        std::string date;
    };

    // Adds one track row for `track` and returns its id. Nothing reaches
    // the file before commit().
    //   - The artist, album, genre, label, key and artwork rows the track
    //     names are looked up by their exact spelling and made where
    //     missing, each on its table's last page or a new one
    //     (appendPlaylistEntries() says how a page is started). An album
    //     is the pair of its name and its album artist, and has no artist
    //     when the file names no album artist, as in rekordbox's exports.
    //   - Every new id is one above the highest its table has ever held,
    //     rows marked deleted included; a track's also above every id a
    //     playlist or history entry names. So nothing a removed row left
    //     behind is inherited.
    //   - The track row is rekordbox 7.2.18's, field for field
    //     (pdb_row_encoding.hpp). What rekordbox takes from its own
    //     collection is none: the collection's ids 0, the three update
    //     counters empty. It is given the 48 bytes of room rekordbox
    //     leaves after a track row, which is what a later edit of its
    //     comment or path has to grow into.
    //   - The new row is then read back with the app's own parser, every
    //     string and every name its ids lead to; one that does not read
    //     as written is not kept (std::runtime_error, the buffer as it
    //     was).
    //   - What it looks up (the paths named, the names, the highest ids)
    //     comes from the writer's row index, built from the buffer once
    //     and kept up to date by every call that changes rows, and the
    //     read back reads the pages the rows are on: a track costs the
    //     same whatever the file already holds, so one writer can take a
    //     whole import. A refused track takes back only the pages it
    //     wrote.
    // Refused with std::invalid_argument, the buffer as it was: an empty
    // title; a text that is not UTF-8 or ends in a blank
    // (domain::isStorableText); a date that is not a day as YYYY-MM-DD; a
    // path that is not the one plain spelling from the stick's root (no
    // empty name, "." or ".."); a file type with no number (mp3, m4a,
    // flac, wav, aif, aiff are known); a tempo outside 0
    // to 1000, a negative number, or one past what its field holds (a
    // file of 4 GiB or more, a length over 65535 s); a file some present
    // row already names, compared as the stick's filesystem compares
    // names; an analysis file another row names; an analysis or artwork
    // path not under /PIONEER/. Throws PdbPageFull, the buffer as it
    // was, when a row cannot be placed, or the page it would go to does
    // not add up; std::runtime_error when an id cannot be given (the
    // table holds one at the top of the range).
    uint32_t addTrack(const NewTrack &track);

    // The id addTrack() gives the next artwork row it makes, so that a
    // caller can name the cover's file after it before the row exists:
    // rekordbox calls the file of artwork row N "aN.jpg"
    // (artworkPathFor). Throws std::runtime_error when the table holds an
    // id at the top of the range.
    uint32_t nextArtworkId() const;

    // "/PIONEER/Artwork/00001/a7.jpg" for letter 'a' and id 7: the folder
    // is id / 20 + 1 in five digits, as in rekordbox's exports (00001
    // holds 1 to 19, 00002 holds 20 to 39). Letter 'a' is export.pdb's,
    // 'b' OneLibrary's image row of that id. The larger picture is the
    // same name with "_m" before ".jpg".
    static std::string artworkPathFor(char letter, std::uint64_t id);

    // Why addTrack() would refuse `track` for what it is, whatever the
    // library holds: every std::invalid_argument above but the two that
    // need the library (a file or an analysis file a row already names),
    // and a row whose texts do not fit a page. Empty when it would not.
    // For a caller that has to know before it copies a file.
    static std::string newTrackRefusal(const NewTrack &track);

    // The ids of the track rows whose file_path is `pathOnStick` as
    // export.pdb spells it ("/Contents/Artist/track.mp3"), space padding
    // ignored. More than one when the file was imported twice.
    std::vector<uint32_t> trackIdsWithFilePath(const std::string &pathOnStick) const;
    // The ids of the track rows the readers list for `file`, absolute on
    // the stick whose PIONEER folder is `pioneerRoot` (the real one, also
    // when this writer edits a scratch copy): every row whose file_path,
    // joined to the stick as the readers join it (trackFilePathOnStick()),
    // has the file's application::normalizedPathKey. So a row stored as
    // "//Contents/x.mp3", "/Contents/./x.mp3" or in another letter case
    // is found for the file, as the readers list it; more than one when
    // the file was imported twice or is stored in two spellings.
    //
    // A row whose joined path is spelled otherwise than `file` (its
    // separators aside) is not the file's when the stick's folders say
    // the two are two files, both there (paths::sameFileOnStick(): a
    // case-sensitive stick can hold "A.mp3" beside "a.mp3"); when either
    // is not there, or the folders cannot tell, the key decides. So a
    // file not there yet when it is looked up (an import before its copy)
    // is answered by the key alone, which on a case-sensitive stick can
    // take another file's row for its own: a change that wants exactly
    // one row (Import's read-back of the row it made) refuses then, any
    // other acts on the rows the key gives. Before #152 only Delete
    // Tracks looked a file's rows up by the key; every other change used
    // the exact spelling then and did not reach that row (#171).
    //
    // With them, first, the rows trackIdsWithFilePath() finds for `file`'s
    // own spelling below the stick root (paths::spellingBelowStickRoot():
    // from the strings, never the filesystem, so the caller's letters on
    // every platform and a link not followed, #180). Those rows first,
    // then the others in table order, each once, so a caller taking one
    // row takes the row in the spelling it named where there is one, as
    // OneLibrary's lookup does.
    //
    // The first call for a stick reads every row's path once; the answer
    // is kept and follows the rows this writer adds or removes after.
    // Throws as trackIdsWithFilePath() does when a row's file_path cannot
    // be read.
    //
    // With `ask` (a delete, an edit in Browse): a row in another spelling
    // is taken only while the stick says it is the file's
    // (paths::AskWhoseRow).
    std::vector<uint32_t> trackIdsForFile(const std::string &pioneerRoot, const std::string &file,
                                          paths::AskWhoseRow *ask = nullptr) const;
    // The ids of the present track rows whose analyze_path names the
    // analysis file `analyzePath` ("/PIONEER/USBANLZ/P01E/00009ECC/
    // ANLZ0000.DAT") or one of its siblings: rekordbox writes a track's
    // analysis as up to three files that differ only in extension (.DAT,
    // .EXT, .2EX), and a row names the .DAT for all three. Compared by
    // application::normalizedPathKey, whatever audio file each row names,
    // in table order. For a change about to write analysis files, to find
    // the rows of other audio files that would show what it writes.
    //
    // From the row index's analysis paths (kept as trackIdsForFile()'s
    // rows are: built once, following the rows this writer adds, dropped
    // and built again after any other change of a track row), so a save
    // asking it per track walks the table once. Throws what the parser
    // threw when any row's file_path or analyze_path cannot be read: such
    // a row may name the file, and an answer without it would say no row
    // does.
    std::vector<uint32_t> trackIdsNamingAnalysisFile(const std::string &analyzePath) const;
    // Throws what the parser threw for the first present track row whose
    // file_path, else whose analyze_path, cannot be read (the throws of
    // trackIdsNamingAnalysisFile(), whatever file is asked); nothing on a
    // table that reads. For a change that has to know before it looks a
    // row's analysis path up one at a time (findAnlzPathForTrackId(), which
    // parses the whole file per row). From the row index, as those calls.
    void checkTrackStringsReadable() const;
    // Every present track row's id and file_path as stored, space padding
    // trimmed, in table order: for a caller that matches rows to a file by
    // its own rule rather than by the exact bytes. Throws as
    // trackIdsWithFilePath() does when a row's file_path cannot be read.
    std::vector<std::pair<uint32_t, std::string>> trackFilePaths() const;
    // Whether any playlist has an entry for the track.
    bool trackInAnyPlaylist(uint32_t trackId) const;
    // The ids of the playlists with an entry for the track, one a folder
    // or no playlist (any more) has as well: what removePlaylistEntries()
    // has to be asked for before the track's row goes.
    std::set<uint32_t> playlistsHolding(uint32_t trackId) const;
    // The same for several, in one walk: each playlist with those of
    // `trackIds` it has.
    std::map<uint32_t, std::set<uint32_t>> playlistsHoldingAnyOf(const std::set<uint32_t> &trackIds) const;

    // The playlist tree as export.pdb holds it now: every playlist and
    // folder, with its parent (0 for the top level) and its place there.
    struct PlaylistTreeNode
    {
        uint32_t id = 0;
        uint32_t parentId = 0;
        uint32_t sortOrder = 0;
        bool isFolder = false;
        std::string name;
    };
    std::vector<PlaylistTreeNode> playlistTree() const;

    // Adds a playlist (or a folder) named `name` under parentId (0: the
    // top level; otherwise a folder), at `position` among its siblings
    // (default: last). Done the way rekordbox does it (#62's reference
    // export): every row of that level is deleted and written again,
    // sort_order 0 on, the new one among them; its id is one above any
    // the tree has had, so a removed playlist's id is never reused. The
    // name is encoded as rekordbox encodes it (short ASCII up to 126
    // bytes, long ASCII, or UTF-16). Throws std::invalid_argument for an
    // empty name, a '/' in it, a name its level already has (playlists
    // are matched by path across the libraries) or a parent that is not
    // a folder, PdbPageFull when the
    // rows cannot be placed; nothing changes then. Returns the new id.
    // titleMayHoldSlash lets a '/' through for a caller that found the
    // parent by its titles and checks by titles (#347): the format keeps
    // any character, the refusal only guards path-matching callers.
    uint32_t createPlaylist(uint32_t parentId, const std::string &name, bool isFolder,
                            std::optional<size_t> position = std::nullopt, bool titleMayHoldSlash = false);

    // Deletes a playlist, or a folder with everything in it: the tree
    // rows of the node and its descendants, every entry of each playlist
    // among them, and the rest of its level written again, sort_order 0
    // on, as rekordbox did when deleting Q1 and the folder F1. Tracks
    // stay: rekordbox also deleted the tracks no other playlist held, and
    // Seabass does not delete music with a playlist. Returns how
    // many playlists and folders went (0 when there is no such id).
    size_t deletePlaylist(uint32_t id);

    // Renames a playlist or folder (its children stay under it, so their
    // paths follow): the level it is in is deleted and written again,
    // sort_order 0 on, in its order, the node's name encoded as
    // createPlaylist() encodes one, as rekordbox writes every change of a
    // level (#62: create, reorder, delete). Its id, place and entries
    // stay. Refuses as createPlaylist() does (an empty name, a '/', a name
    // its level already has) and an id that is not there, changing
    // nothing; PdbPageFull when the level cannot be placed. Returns false
    // when the name is that already. titleMayHoldSlash lets a '/' through
    // as createPlaylist's does, for a caller that names playlists by their
    // titles (#324): the node is found by its id either way.
    bool renamePlaylist(uint32_t id, const std::string &name, bool titleMayHoldSlash = false);

    // Moves a playlist or folder (with everything under it) into the
    // folder newParentId (0: the top level), before the sibling beforeId
    // there, or last when there is none. The same parent is a reorder.
    // Each level touched (the one it leaves and the one it joins) is
    // deleted and written again, sort_order 0 on with no gaps, as
    // rekordbox writes every change of a level (#62). Its id, name and
    // entries stay; its children keep pointing at it. Throws
    // std::invalid_argument, changing nothing, for an id that is not
    // there, a parent that is not a folder, a parent that is the node or
    // lies under it, a name the new level already has, or a beforeId not
    // in the new level; PdbPageFull when the rows cannot be placed.
    // Returns false when the node is there already.
    bool movePlaylist(uint32_t id, uint32_t newParentId, std::optional<uint32_t> beforeId = std::nullopt);
    // Puts the children of the folder parentId (0: the top level) into
    // the order of ids, which must be exactly the ids of that level, each
    // once (std::invalid_argument otherwise, nothing changed). The level
    // is deleted and written again, sort_order 0 on, as rekordbox writes
    // every change of a level (#62); ids, names, parents and entries
    // stay. Returns false, writing nothing, when the order is that
    // already; PdbPageFull when the rows cannot be placed.
    bool reorderPlaylistLevel(uint32_t parentId, const std::vector<uint32_t> &ids);

    // Puts playlistId's entries in the order of trackIds, which must hold
    // exactly the tracks it has (std::invalid_argument otherwise): the
    // entries are deleted and added again, entry_index 1 on, as rekordbox
    // did moving a05 to the top of Q1, or changed where they are as
    // removePlaylistEntries() says. Returns false, writing nothing, when
    // the order is already that.
    bool reorderPlaylist(uint32_t playlistId, const std::vector<uint32_t> &trackIds);
    // Throws PdbPageFull where playlistId could not be written anew, also
    // when this writer would not have to: a save may write its rows to the
    // stick between two edits, and the next one then needs the room.
    void requireRoomForPlaylist(uint32_t playlistId) const;
    // playlistId's track ids in its order (entry_index), as many times as
    // the playlist lists each: the order reorderPlaylist() is handed back.
    std::vector<uint32_t> playlistTrackIds(uint32_t playlistId) const;

    // Bumps the sequence number for every page touched this session
    // (page.sequence <- the header's current sequence; then the header's
    // own sequence is incremented -- matching the order the format's own
    // doc comment describes), lists every playlist page rows were deleted
    // from on its table's index page as rekordbox does, re-parses the result to confirm it's
    // structurally valid, then atomically replaces the file at pdbPath
    // with the edited copy (fsync'd/flushed before the rename). Returns
    // false, leaving the original file completely untouched, if nothing
    // was ever successfully edited, the file on disk changed since
    // construction, the edited buffer fails to re-parse, or the
    // write/rename failed; commitRefusal() then says which.
    //
    // The re-parse includes, for every table this writer added a row to
    // since it opened the file or last committed, a walk of that table's
    // pages with the app's parser: every present row's fixed fields and,
    // in the tables of names (artists, albums, genres, labels, keys,
    // artwork), its name are read, and every row added has to be reached
    // through the table's page chain. A table the writer did not add to is
    // left to the reader that meets it.
    bool commit();
    // Why the last commit() returned false, in a plain sentence; empty
    // after one that wrote the file.
    const std::string &commitRefusal() const { return m_commitRefusal; }
    // The same as whole sentences for the DJ: "Could not write export.pdb
    // for X. Why, and what to do." `forWhat` empty: without the "for X".
    std::string notWrittenText(const std::string &forWhat = {}) const;
    // Whether the file as it was read reads back whole with Seabass's own
    // parser, as commit() checks before it writes: a change that writes
    // other files before its rows asks this first, so a library commit()
    // would refuse (a damaged page, #568) costs it nothing. False sets
    // commitRefusal() and notWrittenText() as a refused commit() does.
    // Meant before any edit.
    bool readsBackAsItCame();
    // The SHA-256 of the file as it was read, before any edit: whether two
    // writers of one file read the same.
    const infrastructure::hashing::Sha256Digest &digestAsRead() const { return m_originalDigest; }

    // Closes one edit of a writer that several edits share, as a save's
    // changes share one (sharedPdbRows()): does to the pages written since
    // the last endEdit() or commit() what commit() does to them (each
    // page's last transaction for the rows deleted from it, the playlist
    // pages listed on their table's index page, each page's sequence and
    // then the header's), without writing anything. So the file one
    // commit() writes at the end is byte for byte the file a writer per
    // edit, each committed in turn, would have left: a page that one edit
    // appended to and a later one deleted from ends with the later edit's
    // transaction, as it did when every edit was committed on its own.
    // Except for a playlist written anew more than once before a commit(),
    // which uses its rows again (removePlaylistEntries()). A no-op when
    // nothing was written since the last close.
    void endEdit();

    // How many fields this writer had to cut a placeholder short to fit.
    //
    // Truncation is the contract, not a fault: a row cannot grow without
    // reflowing its page, so every overwrite here preserves the byte
    // length, and anonymizationPlaceholder() puts its hash in front of
    // the readable word precisely because the tail is what gets eaten.
    // What a finished export could not say, until this existed, is how
    // many of its fields were too small to carry a whole placeholder --
    // which is the difference between "the hash is in there" and "the
    // hash is in there and so is half a word of the original".
    //
    // Counted per field, across every row this writer touched. The
    // blank-out slots (ISRC, texter, message, mix name) are not counted:
    // empty text never truncates.
    std::size_t truncatedTextFields() const { return m_truncatedTextFields; }

    // Whether anything was written to the buffer since construction or the
    // last commit(): what commit() would refuse for want of.
    bool hasEdits() const { return !m_editedPageIndices.empty() || m_editsClosed; }
    const std::string &path() const { return m_pdbPath; }

    // For tests: the work this thread's writers have done, counted from
    // the first. rowsVisited counts the rows of every whole-table walk
    // (the parser's and the raw one that finds an id), tableWalks the
    // walks, bytesCopied the bytes taken aside to undo an edit.
    struct WorkCounts
    {
        std::size_t rowsVisited = 0;
        std::size_t tableWalks = 0;
        std::size_t bytesCopied = 0;
    };
    static WorkCounts workCountsForTesting();
    // For tests: false makes addTrack(), setTrackTempoAndKey(),
    // nextArtworkId(), trackIdsWithFilePath() and appendPlaylistEntries()
    // answer as they did before the row index (commit f4362099), by
    // walking the tables on every call and copying the whole buffer to
    // undo a refused edit: the reference a test holds the indexed answers
    // against. Such a writer never builds the index. True by default.
    void setIndexedForTesting(bool indexed) { m_indexed = indexed; }
    // For tests: the buffer the writer edits, to make of it what a bug in
    // this class could (a page linked wrongly, a page that no longer
    // parses) and see commit() refuse it.
    std::string &bufferForTesting() { return m_buffer; }
    // For tests: builds every part of the row index not built now.
    void buildIndexForTesting();
    // For tests: how each built part of the row index differs from one
    // built afresh from the buffer; empty when none does.
    std::string indexMismatchForTesting() const;

private:
    std::size_t m_truncatedTextFields = 0;
    Format m_format = Format::Export;
    std::string m_pdbPath;
    std::string m_buffer;
    // The pages written since the last endEdit() or commit().
    std::set<uint32_t> m_editedPageIndices;
    // Whether an endEdit() since the last commit() closed pages that
    // commit() has still to write.
    bool m_editsClosed = false;
    std::string m_commitRefusal;
    // Rows deleted since the last endEdit() or commit(), by page, as row
    // indices: closed, they are recorded as the page's last transaction,
    // the way rekordbox does, unless the page was also appended to in the
    // same edit (appendRowsToPage() writes its own).
    std::map<uint32_t, std::set<uint32_t>> m_deletedRowsByPage;
    std::set<uint32_t> m_appendedPages;
    // What endEdit() and commit() do to the pages written since the last
    // close.
    void closeEdit();
    // Where placeRows() puts new rows of one table: how many on its last
    // page, or how many on each new page.
    struct RowPlacement
    {
        size_t tableEntry = 0;
        uint32_t tableType = 0;
        uint32_t lastPage = 0;
        size_t onLastPage = 0;
        std::vector<size_t> perNewPage;
    };
    // One playlist_tree row to write: sort_order is its place in the level.
    struct TreeRowSlot
    {
        uint32_t id = 0;
        uint32_t parentId = 0;
        bool isFolder = false;
        std::string nameBytes;
    };
    RowPlacement placeRows(uint32_t tableType, const std::vector<std::string> &rows) const;
    // Whether a new page of the table could be started now: its last page
    // leads to its empty candidate, and that page is empty.
    bool canStartPage(uint32_t tableType) const;
    // trackCommentCapacity() for the track row at `rowBodyOffset`, told
    // whether the track table can take a new page.
    std::optional<TrackCommentCapacity> commentCapacityOfRow(size_t rowBodyOffset, bool newPagePossible) const;
    static size_t rowsFitting(uint32_t numRowOffsets, uint16_t freeSize, const std::vector<std::string> &rows, size_t from);
    void writeRows(const RowPlacement &placement, const std::vector<std::string> &rows);
    uint32_t startPage(size_t tableEntry, uint32_t tableType);
    void appendRowsToPage(uint32_t pageIndex, const std::vector<std::string> &rows, size_t &next, size_t count);
    // A row's place: its page and its number there.
    struct RowAt
    {
        uint32_t page = 0;
        uint32_t row = 0;
        auto operator<=>(const RowAt &) const = default;
    };
    // The one whose present bit is `bit` of the flags at `presentFlagsOffset`.
    RowAt rowAt(uint32_t pageIndex, size_t presentFlagsOffset, uint16_t bit) const;
    // Places one row of `tableType`, built by `rowAt` from the number it
    // will have on its page (which artist, album and track rows repeat
    // inside themselves), and says where it went.
    RowAt addRow(uint32_t tableType, const std::function<std::string(uint32_t rowIndex)> &rowAt);
    uint32_t addTrackUnindexed(const NewTrack &track);
    bool setTrackTempoAndKeyUnindexed(uint32_t trackId, double bpm, const std::string &key, bool *keyWritten);
    bool setTrackGenreUnindexed(uint32_t trackId, const std::string &genre);

    // The rows appendRowsToPage() wrote since the last commit(), by table
    // type, less those deleted again: what commit() makes sure its table's
    // page chain reaches. They are on no stick yet, so
    // rewritePlaylistEntries() writes over them: none may stay in here
    // after a commit() that landed, and no row the file came with may be put
    // in.
    std::map<uint32_t, std::set<RowAt>> m_rowsAdded;
    // Why the tables rows were added to do not read back, or empty when
    // they do (commit()).
    std::string addedRowsRefusal() const;

    // What addTrack() and the calls a save makes per track look up, built
    // from the buffer once per part, on first use, and kept up to date by
    // every call that adds rows to an indexed table (appendRowsToPage()).
    // A call that changes indexed rows in any other way (deletes one,
    // rewrites a name or a path, zeroes the space of deleted rows) drops
    // the part, which is built again when next asked.
    struct NameTableIndex
    {
        // The highest id any row offset of the table leads to, rows marked
        // deleted included.
        uint32_t highestId = 0;
        // The lowest id of a present row spelled so, id 0 left out.
        std::map<std::string, uint32_t> idByName;
        // Where the present row of each id is: the last in table order
        // when two have one.
        std::map<uint32_t, RowAt> rowById;
        bool operator==(const NameTableIndex &) const = default;
    };
    struct AlbumTableIndex
    {
        uint32_t highestId = 0;
        // (album artist id, name) to the id the walk addTrack() made before
        // the index would find: over the present rows spelled so, in table
        // order, an id replaces the one found when none is found yet (0) or
        // it is lower. So it is the lowest id, except that a row of id 0
        // takes the place of a higher one and the next row's id follows it
        // whatever it is (3, 0, 5 in table order give 5). 0: none, and a
        // new album is made.
        std::map<std::pair<uint32_t, std::string>, uint32_t> idByArtistAndName;
        // Rows of id 0 left out.
        std::map<uint32_t, RowAt> rowById;
        bool operator==(const AlbumTableIndex &) const = default;
    };
    // A string of a row that the app's parser cannot read: what it threw.
    // Equal by the message, which is what a test can compare.
    struct Unreadable
    {
        std::string what;
        std::exception_ptr error;
        bool operator==(const Unreadable &other) const { return what == other.what; }
    };
    struct TrackTableIndex
    {
        uint32_t highestId = 0;
        // The present rows in table order: its id and file_path (empty when
        // it cannot be read).
        std::map<std::uint64_t, std::pair<uint32_t, std::string>> rowsInOrder;
        std::uint64_t nextOrder = 0;
        // Places in that order, by application::normalizedPathKey() of the
        // file_path and of the analyze_path.
        std::map<std::string, std::set<std::uint64_t>> byPathKey;
        std::map<std::string, std::set<std::uint64_t>> byAnalysisKey;
        // Ids by file_path as stored, trailing blanks trimmed, in order.
        std::map<std::string, std::vector<uint32_t>> idsByPath;
        // The rows by the file they name, for trackIdsForFile(): each
        // row's id and file_path joined to `stickRoot` as the readers join
        // it, by that path's normalizedPathKey, in order. Made by the
        // first call for a stick root and kept up to date by
        // noteTrackRow() from then on. Compared only when both sides were
        // made for one stick root (indexMismatchForTesting() makes the
        // fresh side's for the root this one has); `folders`, the stick's
        // folders as listed for paths::sameFileOnStick(), is not compared.
        // Dropped with the index, so a removal reads the folders again.
        struct FileKeys
        {
            std::optional<std::string> stickRoot;
            std::map<std::string, std::vector<std::pair<uint32_t, std::string>>> rows;
            paths::FolderNames folders;
            bool operator==(const FileKeys &other) const
            {
                return !stickRoot || !other.stickRoot || *stickRoot != *other.stickRoot || rows == other.rows;
            }
        };
        FileKeys byFileKey;
        // Places of the rows whose file_path, or (of a row whose file_path
        // reads) whose analyze_path, the parser cannot read, with what it
        // threw: the walks the index replaced read those strings only when
        // they had to and threw there, and so do the indexed calls.
        std::map<std::uint64_t, Unreadable> unreadablePath;
        std::map<std::uint64_t, Unreadable> unreadableAnalysis;
        bool operator==(const TrackTableIndex &) const = default;
    };
    struct EntryTableIndex
    {
        // The highest track id any row offset of the table leads to.
        uint32_t highestTrackId = 0;
        struct Playlist
        {
            uint32_t highestEntryIndex = 0;
            std::multiset<uint32_t> trackIds;
            bool operator==(const Playlist &) const = default;
        };
        // Present entries, by playlist.
        std::map<uint32_t, Playlist> byPlaylist;
        bool operator==(const EntryTableIndex &) const = default;
    };
    // The parts, by table type: tracks 0, genres 1, artists 2, albums 3,
    // labels 4, keys 5, playlist entries 8, history entries 12, artwork 13.
    struct RowIndex
    {
        std::optional<TrackTableIndex> tracks;
        std::map<uint32_t, NameTableIndex> names;  // genres, artists, labels, keys, artwork
        std::optional<AlbumTableIndex> albums;
        std::optional<EntryTableIndex> entries;
        std::optional<uint32_t> historyHighestTrackId;
    };
    // `filePath` and `analyzePath` read the row's strings, and may throw.
    static void noteTrackRow(TrackTableIndex &index, uint32_t id, const std::function<std::string()> &filePath,
                             const std::function<std::string()> &analyzePath);
    static void noteNameRow(NameTableIndex &index, uint32_t id, const std::string &name, RowAt at);
    static void noteAlbumRow(AlbumTableIndex &index, uint32_t id, uint32_t artistId, const std::string &name, RowAt at);
    static void noteEntryRow(EntryTableIndex &index, uint32_t playlistId, uint32_t trackId, uint32_t entryIndex);
    // The index's rows by file for the stick at `stickRoot`, made afresh
    // from rowsInOrder when it was made for another root or none.
    static void fileKeysFor(TrackTableIndex &index, const std::string &stickRoot);
    TrackTableIndex &trackIndex() const;
    NameTableIndex &nameIndex(uint32_t tableType) const;
    AlbumTableIndex &albumIndex() const;
    EntryTableIndex &entryIndex() const;
    uint32_t historyHighestTrackId() const;
    // Drops the part of the index for `tableType`; every part when it is
    // nullopt.
    void dropIndex(std::optional<uint32_t> tableType = std::nullopt);
    // Brings the index up to date with rows appendRowsToPage() just wrote.
    void indexRowsAdded(uint32_t pageIndex, uint32_t tableType, uint32_t firstRow, const std::vector<std::string> &rows,
                        size_t from, size_t count);
    mutable RowIndex m_index;
    bool m_indexed = true;
    // The stick's folders as listed for trackIdsForFile() without the
    // index (the index keeps its own): kept with the writer, which
    // paths::sameFileOnStick() trusts only where a kept listing cannot
    // mislead it.
    mutable paths::FolderNames m_walkFolders;

    // An edit that is all or nothing (addTrack(), setTrackTempoAndKey()):
    // the pages it writes are taken aside before their first write and put
    // back if it fails, instead of a copy of the whole buffer.
    struct Undo
    {
        size_t sizeBefore = 0;
        std::map<uint32_t, std::string> pages;
        std::vector<uint32_t> newlyEdited;
        std::vector<uint32_t> newlyAppended;
        std::vector<std::pair<uint32_t, RowAt>> rowsAdded;  // by table type
        std::set<uint32_t> tablesIndexed;  // index parts the edit changed
    };
    std::optional<Undo> m_undo;
    void beginUndo();
    void endUndo();
    void undo();
    // Before a write to `pageIndex`: takes it aside, when an edit that
    // can be undone is under way and has not yet.
    void keepPageForUndo(uint32_t pageIndex);
    // The same for every page the `length` bytes at `offset` touch: a
    // table's 16-byte entry in the header can cross into a second page
    // when pages are small and tables many.
    void keepBytesForUndo(size_t offset, size_t length);
    void markEdited(uint32_t pageIndex);
    void markAppended(uint32_t pageIndex);
    void rewritePlaylistEntries(uint32_t playlistId, const std::vector<uint32_t> &trackIds);
    void rewriteTreeLevel(uint32_t parentId, const std::vector<TreeRowSlot> &level);
    static std::vector<TreeRowSlot> siblingsOf(const std::string &buffer, uint32_t parentId);
    static std::string treeRowBytes(const TreeRowSlot &slot, uint32_t sortOrder);
    // Lists a playlist or playlist-tree page this session deleted rows
    // from on its table's index page, as rekordbox does; called by
    // commit().
    // exportExt.pdb's table of tagged tracks too, whose index says besides
    // how many entries the last edit made: `tagPagesListed` counts them.
    void listDeletionInTableIndex(uint32_t pageIndex, uint16_t &tagPagesListed);
    // Clears one row's presence bit with rekordbox's bookkeeping (#62):
    // num_rows one lower and page_flags' 0x10 ("this page has deleted
    // rows") set, as on every page rekordbox deleted from. A row already
    // absent is left alone. `presentFlagsOffset` and `bit` locate it.
    void deleteRowAt(uint32_t pageIndex, size_t presentFlagsOffset, uint16_t bit);
    // The SHA-256 of m_buffer as originally read (before any edits mutate it
    // in place), checked at commit() against a *fresh* read of the real
    // file. The file's time is not asked: on Windows an in-process write
    // that keeps the length leaves it as it was (proven empirically), and on
    // FAT it moves on the same bytes when another program closes the file,
    // which is no change (#271).
    infrastructure::hashing::Sha256Digest m_originalDigest{};
};

}  // namespace seabass::infrastructure::rekordbox
