// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The companion of the rekordbox record (#368):
// <stick>/Seabass/rekordbox-baseline-more.tsv.gz
// (paths::stickRekordboxBaselineMore), beside the record
// (rekordbox_baseline_file.hpp). Facts the record's format version 1 has
// no room for live here, so the record itself stays version 1, which every
// Seabass 1.0 reads (1.0 refuses any other version, and a stick taken back
// to 1.0 would lose its record). 1.0 never opens this file: it reads the
// record as before, and when it writes the record, the companion's bound
// lines stop counting (below), which reads as "not recorded", never as a
// value.
//
// Format version 1: gzip around tab-separated text, the record's helpers
// and escapes (tab, newline and backslash as \t \n \\ in every field after
// the binding):
//
//   seabass-rekordbox-baseline-more<TAB>1<TAB>recordHash<TAB>writer
//   kind<TAB>binding<TAB>pathKey<TAB>field...
//   #sha256<TAB>hex-of-everything-above
//
// recordHash is the value of the record's own #sha256 line when this file
// was written, empty when the stick had no record. A line's binding is
// b (bound: it describes the stick as that record describes it, and counts
// only while the record on the stick is that one) or f (free: it counts
// whatever the record is). Fields after the ones a kind knows are ignored;
// a line of a kind this Seabass does not know is skipped by the reader and
// kept, byte for byte, when the file is written again.
//
// Kinds:
//   g b pathKey genre stickRelativePath
//                       -- the track's genre as both libraries had it
//                          (#368), for the file at that exact path from the
//                          stick root (the record's t line spelling). An
//                          empty genre is "no genre"; a track without a g
//                          line, or whose g line has no path, is "not
//                          recorded". The path decides, byte for byte (no
//                          Unicode normalisation, no case folding): two
//                          files under one pathKey ("Café" in NFC and in
//                          NFD side by side, #473) each have their own
//                          genre, and a file asked under another spelling
//                          than the one recorded (FAT: "É" and "é") has no
//                          line, so it is not recorded, never "no genre".
//   d f pathKey date artist title length stickRelativePath
//                       -- a track the DJ deleted from the stick, on that
//                          day (2026-12-25), its length in whole seconds
//                          ("0": not known). No date: deleted, or left out
//                          of the Sync that settled an x line. Free: rekordbox's next export
//                          puts the track back, and Sync then says so.
//                          deleted_tracks_record.hpp reads and writes it.
//   x f (no pathKey)    -- a damaged companion was replaced by this one, and
//                          with it went d lines nobody could read. Written
//                          by the write that replaces it, whatever its kind,
//                          and kept until a Sync is saved in which the DJ saw
//                          each new track unticked and why
//                          (settleLostDeletions): until then Sync takes no
//                          new track for one the DJ surely did not delete.
//
//   m f, v f, w f       -- rekordbox's My Tags as both sides had them, its
//                          vocabulary, and a save that is changing them
//                          (#369, recorded_my_tags.hpp).
//
// THE INVARIANT a writer of g keeps (and the planner relies on): a bound g
// line says the genre of the LAST STATE IN WHICH BOTH LIBRARIES AGREED on
// it, as the record says the rest of that state; it is never the genre one
// library alone holds. So g is written after the save's commit and after
// the record (which moves the hash it binds to), only where both libraries
// hold one genre then; elsewhere the g line counted before is carried on.
//
// Where the record is written, g must follow it: every save that writes
// the record (recordOriginLedger, which also rewrites the record when a
// save writes export.pdb and the record was current, and
// RecordRekordboxBaselineChange) moves the hash and so makes every g line
// before it stale. So both read the g lines that count BEFORE they write
// the record (countedGenres) and hand them, with the genres both libraries
// agree on after the commit, to rewriteRecordedGenres right AFTER it: the
// one function that writes g after a record, so no record writer can
// forget the genres (#368 S3). A writer of g in an after-commit hook
// (SaveContext::onAfterCommit) runs BEFORE recordOriginLedger writes the
// record in save_loop.cpp: its genres go through
// SaveContext::AfterCommit::genres instead. Cut off between the
// record and this file, a save leaves g bound to the record before it: not
// recorded, never a wrong genre.
//
// Undo Last Save puts this file back with the record (both are backup
// targets of every save that may write the record). 1.0's Undo of a save
// this Seabass made puts back both as well, since it restores every backup
// target the save listed; a record a 1.0 save wrote does not fit the hash,
// so g is not recorded until a save writes them again.
namespace seabass::infrastructure::local
{

inline constexpr int RekordboxBaselineMoreFormatVersion = 1;

// The kinds this Seabass writes or reserves.
inline constexpr std::string_view GenreKind = "g";
inline constexpr std::string_view DeletedKind = "d";
inline constexpr std::string_view DeletionsLostKind = "x";

// One line of the companion. `raw` is the line as it was in the file
// (without its newline), empty for a line not read from one; a line kept
// from the file is written back as `raw`, byte for byte.
struct BaselineMoreLine
{
    std::string kind;
    bool bound = false;
    std::string pathKey;
    std::vector<std::string> fields;  // after pathKey, unescaped
    std::string raw;

    bool operator==(const BaselineMoreLine &other) const
    {
        return kind == other.kind && bound == other.bound && pathKey == other.pathKey && fields == other.fields;
    }
};

// What the companion says once it has been weighed against the record on
// the stick.
struct BaselineMoreReading
{
    enum class File
    {
        Missing,  // no companion: nothing is recorded
        Damaged,  // there and refused (`error`): nothing is recorded
        Read,
    };
    File companion = File::Missing;
    // The record beside it: Missing, Damaged (refused by
    // readRekordboxBaselineHash) or Read with its hash in recordHash.
    File record = File::Missing;
    std::string recordHash;
    // The companion's own header value (when Read).
    std::string boundToHash;
    std::string writer;
    // Why the companion or the record was refused; the companion's
    // reason first.
    std::string error;
    // Why the companion is Damaged, when it is: it could not be read at
    // all (an I/O error, not a regular file), or a newer Seabass wrote it.
    bool companionUnreadable = false;
    bool companionOtherVersion = false;
    // Every line of the companion in file order, every kind, counted or
    // not: what a writer keeps.
    std::vector<BaselineMoreLine> lines;

    // The companion was read, the record was read, and the companion was
    // written with that very record: its b lines count.
    bool boundLinesCount() const
    {
        return companion == File::Read && record == File::Read && !boundToHash.empty() && boundToHash == recordHash;
    }
    // Whether `line` counts: an f line whenever the companion was read, a b
    // line when boundLinesCount().
    bool counts(const BaselineMoreLine &line) const
    {
        return companion == File::Read && (!line.bound || boundLinesCount());
    }
    // Whether the known `kind` is recorded at all (its binding is the
    // kind's: g bound, d free). An unknown kind is never recorded, nor are
    // the tags' here: a companion without them does not say "no tags"
    // (domain::RecordedMyTags::recorded).
    bool kindRecorded(std::string_view kind) const;
    // The lines of `kind` that count.
    std::vector<BaselineMoreLine> countedLines(std::string_view kind) const;
};

// Reads the companion and the record's hash. Never throws for what is on
// the stick: a missing, unreadable or refused file is said in the result
// (refused: bad gzip, magic, version, #sha256 line, escape, a line with no
// kind, binding or pathKey, or a binding other than b and f).
//
// This reads the record a second time. A caller that also uses the
// record's contents (the planner's facts) reads the record ONCE with
// readRekordboxBaselineAndHash and passes what it got to the overload
// below, so the genres it trusts are bound to the very record it plans
// with, not to one a save wrote in between.
BaselineMoreReading readRekordboxBaselineMore(const std::filesystem::path &stickRoot);

// The companion weighed against a record the caller has read already, in
// readRekordboxBaseline's terms: `recordHash` set = the record read, with
// that hash; nullopt with `recordError` empty = no record; nullopt with
// `recordError` set = the record refused. The record on the stick is not
// looked at.
BaselineMoreReading readRekordboxBaselineMore(const std::filesystem::path &stickRoot,
                                              const std::optional<std::string> &recordHash,
                                              const std::string &recordError);

// A track as the record keys it: its pathKey and its exact stick-relative
// path (BaselineTrack::pathKey and stickRelativePath).
using GenreTrack = std::pair<std::string, std::string>;

// The genres recorded, as the planner asks: per track, nullopt for "not
// recorded" and "" for "recorded, no genre".
struct RecordedGenres
{
    // g is recorded: the companion and the record read and fit.
    bool recorded = false;
    std::map<GenreTrack, std::string> byTrack;

    std::optional<std::string> genreOf(const std::string &pathKey, const std::string &stickRelativePath) const
    {
        if (!recorded) {
            return std::nullopt;
        }
        const auto at = byTrack.find({pathKey, stickRelativePath});
        return at == byTrack.end() ? std::nullopt : std::optional<std::string>(at->second);
    }
};
// genreOf compares the path byte for byte. Counts none of: a g line with
// no genre or no path field, with an empty pathKey or path, or with the
// binding f; two g lines of one pathKey and exact path. Fields after the
// path are ignored.
RecordedGenres recordedGenres(const BaselineMoreReading &reading);

// What a write did beside writing.
struct BaselineMoreWriteNote
{
    // The companion there was refused (Damaged, never another version):
    // it records nothing, and the new file replaces it, with an x line.
    bool replacedDamaged = false;
    std::string damage;
    // b lines of other kinds dropped because the record is a new one.
    std::size_t staleBoundDropped = 0;
};

// Replaces every line of `kind` with `lines` and writes the companion bound
// to the record on the stick now. Call it after the record is written in
// the same save. Read first: every line of another kind is kept as it was
// in the file, except that when the record's hash is not the one the file
// was written with, every b line of every kind (unknown ones too) goes
// first; f lines always stay. The new lines come after the kept ones.
//
// `beforeWrite` is called with the file's path (UTF-8) before anything on
// the stick changes (SaveContext::backupOnceRemovable), then the file is
// replaced with writeFileDurablyAtomic.
//
// False with `error` set and nothing written when: a line is not of
// `kind`, `kind` is empty or holds anything but lowercase ASCII letters, a
// line is bound while the stick has no record (there is nothing to bind
// to), a g line has an empty pathKey or path, the binding f or other than
// two fields (genre, path), two g lines share a pathKey and path; the record or the companion cannot
// be read from the stick (an unreadable record, a companion of another
// version, which a newer Seabass wrote; a companion that cannot be read at
// all: it cannot be looked at or opened, is not a regular file, or the read
// fails part way); the stick root is not a directory; the write fails. A
// companion that was read and is rejected (bad gzip, magic, #sha256 line,
// escape, frame) records nothing and is replaced (`note`); one that could
// not be read may hold lines that still count, so it is never replaced. `beforeWrite` and `error` are required; `note` may be
// null.
bool writeRekordboxBaselineMoreKind(const std::filesystem::path &stickRoot, std::string_view kind,
                                    const std::vector<BaselineMoreLine> &lines,
                                    const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                    BaselineMoreWriteNote *note = nullptr);

// The same for several kinds in one write, so that they change together or
// not at all. Refused too: a kind given twice, and a My Tags line that is
// bound (recorded_my_tags.hpp).
struct BaselineMoreKind
{
    std::string kind;
    std::vector<BaselineMoreLine> lines;
};
bool writeRekordboxBaselineMoreKinds(const std::filesystem::path &stickRoot, const std::vector<BaselineMoreKind> &kinds,
                                     const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                     BaselineMoreWriteNote *note = nullptr);

// writeRekordboxBaselineMoreKind for g: one bound line per track (pathKey,
// stickRelativePath), "" for a track recorded with no genre.
bool writeRekordboxBaselineGenres(const std::filesystem::path &stickRoot,
                                  const std::map<GenreTrack, std::string> &genreByTrack,
                                  const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                  BaselineMoreWriteNote *note = nullptr);

// The g lines that count, read BEFORE a record write, whose new hash makes
// them stale. A companion, or a record, that could not be read is not one
// with no genres: Unreadable, and rewriteRecordedGenres then writes no g
// over the file and says so.
//
// What survives that: only the companion's bytes, not the genres. The
// record is written all the same, so its new hash leaves the g lines in
// the file bound to the record before; the next save reads them as not
// recorded and carries nothing. Unreadable delays the loss to that save;
// it does not prevent it. Either way the genres read as "not recorded",
// never as "no genre" or a wrong one, and Sync asks about them until a
// save records them again. A companion that was read and rejected (bad
// gzip, magic, #sha256 line, escape, frame) is Read with nothing counted,
// and the next write replaces it.
struct CountedGenres
{
    enum class State
    {
        Read,          // byTrack is what counts (empty when g is not recorded)
        Unreadable,    // the companion, or the record, could not be read (`error`)
        OtherVersion,  // a newer Seabass wrote it: not this Seabass's to write
    };
    State state = State::Read;
    std::map<GenreTrack, std::string> byTrack;
    std::string error;
};
CountedGenres countedGenres(const std::filesystem::path &stickRoot);

// The genres of a save, as the record writers hand them to
// rewriteRecordedGenres (#368 S3; SaveContext::AfterCommit::genres).
struct GenresAfterCommit
{
    // EVERY track whose genre both libraries agree on after the commit, by
    // its exact path, not only the ones this save changed: a Sync passes
    // all of them. A genre one library alone holds is never here.
    std::map<GenreTrack, std::string> agreed;
    // The pathKeys nothing is carried for: a genre this save changed and
    // could not read back from both libraries after the commit; and,
    // written or not, a file whose export.pdb and Engine rows agree while
    // OneLibrary's does not, or that is in both and could not be compared
    // (unread, two spellings, an Engine path tied to two files). Where
    // export.pdb and Engine differ, the recorded genre is carried.
    std::set<std::string> unknownKeys;
    // The plain pathKeys the stick tells apart into files of their own
    // (#474: twins, "Café" with é as one character and as e plus an
    // accent). A track under one goes by its exact path alone: one twin
    // agreed or unknown says nothing of the other.
    std::set<std::string> apartKeys;
    // Every spelling the libraries have of a file under an apartKey; a
    // record path under one that is none of these is forgotten, as it
    // cannot be told whose it is.
    std::set<std::string> apartPaths;
    // Of those, the spellings of files nothing is carried for, as
    // unknownKeys says of a plain key.
    std::set<std::string> unknownPaths;
    // This save changed a genre: the record must move with it (a write, for
    // recordSave). `agreed` alone does not say so, as it lists every track.
    bool changed = false;
    // A change of this save could not say which genres it wrote (its
    // genresWritten() threw): any file's may have moved, so nothing counted
    // before is carried, and only `agreed` is recorded.
    bool forgetAll = false;
};

// The genres to record beside a record of `recordTracks`, per track:
// - its exact (pathKey, path) in `after.agreed`: that genre;
// - its pathKey in `after.agreed` under another spelling of the path, or
//   in `after.unknownKeys`: none (forgotten, never the old one carried as
//   if it still held);
// - under an `after.apartKeys` key not in `after.unknownKeys`, by its
//   exact path alone instead: agreed for that path, or forgotten where the
//   path is in `after.unknownPaths` or not in `after.apartPaths`;
// - otherwise the genre `counted` before the record was written for its
//   exact path, under whichever key (#474: a twin's own key, which it
//   loses once its partner is gone), unless `after.forgetAll`.
// A track the record does not list gets no line. A track is asked by its
// own (pathKey, path) and by the plain key of its path (#474: two files
// that share a key have keys of their own in the record, while `after`
// and an older companion speak of the plain one; the exact path is one
// file's alone).
std::map<GenreTrack, std::string> genresToRecord(const std::vector<GenreTrack> &recordTracks,
                                                 const std::map<GenreTrack, std::string> &counted,
                                                 const GenresAfterCommit &after);

struct TagsAfterCommit;  // recorded_my_tags.hpp

// THE function every record writer calls right after writing the record
// (#368 S3): reads the record now on the stick, works out genresToRecord
// and writes them bound to it (writeRekordboxBaselineGenres). Never throws:
// whatever goes wrong, the beforeWrite hook throwing included, is false
// with `error` set, and the g lines left there are bound to the record
// before, so they count for nothing, never for a wrong genre.
//
// True and nothing written: nothing to record and no companion to rebind;
// or `counted` is OtherVersion, and the newer Seabass's file is left as it
// is (`note` says so, for the log: no warning on every save, as nothing
// the user can do changes it short of using that Seabass). False:
// `counted` is Unreadable (nothing is written over a file that may hold
// genres), the record cannot be read, the write is refused or fails.
//
// `tags`: a Sync's My Tags (#369), written with the genres in one write, or
// not at all like them. Null for every other save, which leaves the tags
// recorded as they are, but for the files the record does not list any more.
bool rewriteRecordedGenres(const std::filesystem::path &stickRoot, const CountedGenres &counted,
                           const GenresAfterCommit &after, const std::function<void(const std::string &)> &beforeWrite,
                           std::string *error, std::string *note = nullptr, const TagsAfterCommit *tags = nullptr);

}  // namespace seabass::infrastructure::local
