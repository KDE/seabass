// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "domain/cue_tolerance.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// Shared low-level helpers used by both intra-library duplicate detection
// (DuplicateTrackFinder) and cross-format track matching (TrackMatcher,
// and the local-machine cue restore path).

// Lowercases and strips whitespace, so "Song.mp3" and "song.mp3 " compare
// equal.
std::string normalizeFilename(const std::string &filename);

// Whether two spellings of one application::normalizedPathKey differ in how
// an accent is written: folding a letter's case leaves the characters and
// the combining accents where they are, composing an accent does not.
bool accentsWrittenOtherwise(const std::string &a, const std::string &b);

// Which of `paths` (spellings of one key) is the track spelled `path`
// (#488, #490): the one spelled exactly so, otherwise the only one whose
// accents are written as in `path` (a difference in capitals alone is one
// file on a stick). Nothing where none is, or where two are.
std::optional<std::size_t> spelledAs(const std::vector<std::string> &paths, const std::string &path);

// Tracks under different filenames are still the same song if title+artist
// match exactly -- filenames can differ across formats/re-imports (e.g. a
// filename that embeds a playlist index), so this is the primary signal
// for matching the same underlying song across libraries. Empty
// title/artist is too weak to match on, so those return nullopt rather
// than colliding on an empty key. The two fields are joined with \x1f,
// which cannot be typed (and is taken out of both fields first), so a
// "|" in a title or artist cannot make two different tracks share a key
// (#329).
std::optional<std::string> titleArtistKey(const Track &track);

// The key as builds before #329 packed it, with "|" between the fields.
// Only for the local stores' one time rekey: a stored key is moved to
// titleArtistKey() only when it equals this one, built from the same row.
std::optional<std::string> pipeJoinedTitleArtistKey(const Track &track);

// Pairs up tracks from two lists believed to be the same underlying song.
// Exact resolved file path is checked first and, when both sides have
// one, is decisive on its own -- the two rows describe the same physical
// file on the same stick regardless of which catalog's database is
// describing it, the strongest signal available and immune to metadata
// quality issues on either side. Falling back (when a file path is
// missing on one side, e.g. a broken row) to title+artist as the primary
// metadata signal (see titleArtistKey), then filename when either side
// is missing title/artist metadata, then requiring duration to match
// within a small tolerance either way. At most one match per `a` track,
// since callers use this to propagate a single track's cues, not to
// build a full many-to-many mapping.
//
// Returned pointers stay valid exactly as long as `a` and `b` do --
// callers matching across formats (TrackMatcher) or against a local
// cue backup (the restore path) both consume the result immediately,
// well within that scope.
//
// Whether a row that has its file may still be matched to another file by
// name. Across sticks it must: a track stored from one stick is the same
// song on another under a different path, which is what Metadata Backup
// and Restore match (AcrossLibraries, the default). Within one stick it
// must not: there a row whose file is present IS that file, and a catalog
// that does not list it has nothing to match (OneStick, what Sync Cue
// Points uses). Sync once paired an Engine-only third copy of a track
// with OneLibrary's row for a different copy that way and wrote one
// file's cues onto the other (WHALESHARK2, 2026-10-02).
enum class MatchScope { AcrossLibraries, OneStick };

// Which spellings of a path open one file on the stick (#86). FAT32 and
// exFAT ignore letter case, so a catalog may list "Akki (De)/x.mp3" for
// the file another lists as "AKKI (DE)/x.mp3" (SHAKEDOWN_8's OneLibrary
// beside its export.pdb and Engine), and the exact path does not pair them.
// A case-sensitive filesystem can hold both as two files, so a shared key
// is only where to look: the filesystem says whether it is one file.
//
// Both injected, because the domain neither keys paths nor reads disks:
// pathKey is application::normalizedPathKey, sameFile asks the filesystem
// and answers true for one file, false for two (a case-sensitive
// filesystem can hold both spellings), and nullopt when it cannot tell
// (a file not there).
struct StickFiles
{
    std::function<std::string(const std::string &)> pathKey;
    std::function<std::optional<bool>(const std::string &, const std::string &)> sameFile;
};

// With `files`, a row whose exact path finds no partner is paired with the
// one row on the other side whose path has the same key, when the key
// names exactly one row on each side and the filesystem says the two are
// one file. Under MatchScope::OneStick it is enough that the filesystem
// does not say two files: a stick can hold one song twice, and when it
// cannot tell, the name fallback would pick whichever twin row it reaches
// first (#307). Only when no row has the track's path key may a
// metadata-matched twin be used. Anything else under a shared key (two
// rows on a side, two files) is left as the exact path left it, never
// picked between.
std::vector<std::pair<const Track *, const Track *>> matchTracks(const std::vector<Track> &a,
                                                                   const std::vector<Track> &b,
                                                                   MatchScope scope = MatchScope::AcrossLibraries,
                                                                   const StickFiles *files = nullptr);

// True if two cue sets are the same, ignoring order and allowing a small
// position tolerance (cross-format conversions round, see
// domain/cue_tolerance.hpp). Slot, kind and place decide (sameCuePlace: a
// loop only equals a loop with the same in and out point); comment and
// colour never do. Pass cueToleranceMsFor() of the two tracks' tempos:
// half a beat when they agree on one, the fallback otherwise, which is
// also the default for a caller with no tempo at all.
bool cueSetsEqual(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b,
                  double toleranceMs = CueFallbackToleranceMs);

// `existing` with each cue moved to the place of its partner in `incoming`
// (position and loop end), everything else of it (kind, pad, colour,
// comment) as it was. The partners are the ones cueSetsEqual() pairs, so
// nothing when it would call the two sets different, and nothing unless
// every partner sits `offsetMs` before its cue to within `withinMs` (both
// ends of a loop): the same cues read that far apart, not cues moved.
std::optional<std::vector<CuePoint>> cuesMovedToPlacesOf(const std::vector<CuePoint> &existing,
                                                         const std::vector<CuePoint> &incoming, double toleranceMs,
                                                         double offsetMs, double withinMs);

// A stored copy of an Engine row's cues as an earlier build misread them,
// and what the metadata store keeps in their place. A row Engine's
// rekordbox import left unplayed holds its cues on rekordbox's timeline;
// before the mark was known the reader added the file's lead-in shift to
// them anyway, so the store holds them that much late with that shift
// beside them (or at 0, before it recorded the shift). The same row read
// now (`incoming` an Engine track with engineCuesOnRekordboxTimeline,
// `incomingCues` its cues as the store takes them) is the same cues: the
// stored ones moved to its places (cuesMovedToPlacesOf()), when every one
// of them is exactly the stored shift later, to MisreadCueWithinMs. A cue
// moved since by more than that is an edit, not a misreading: nothing.
// Nothing too when the stored copy carries no Engine shift
// (`storedShiftMs`), has no cues, or the sets differ.
inline constexpr double MisreadCueWithinMs = 2.0;
std::optional<std::vector<CuePoint>> cuesWithMisreadTimingCorrected(const Track &incoming,
                                                                    const std::vector<CuePoint> &incomingCues,
                                                                    const std::vector<CuePoint> &storedCues,
                                                                    std::optional<double> storedShiftMs,
                                                                    double toleranceMs);

// The same cues, with any colour the target already had put back where
// the incoming cue has none.
//
// Colour is the one part of a cue that each format keeps its own way:
// Engine's memory cue has none at all, an un-set pad reads as no colour,
// and a writer that cannot record one leaves it empty. So a cue coming
// the other way with an empty colour is not someone saying "make this
// one grey" -- it is silence, and silence must not overwrite what is
// already there. A cue that does carry a colour brings it with it.
//
// Matched the way cueSetsEqual matches: hot cues by slot (a loop with a
// loop), memory cues by place within the same tolerance (sameCuePlace).
std::vector<CuePoint> keepExistingColours(std::vector<CuePoint> incoming,
                                          const std::vector<CuePoint> &existing,
                                          double toleranceMs = CueFallbackToleranceMs);

// For cues going from Engine onto rekordbox or OneLibrary, never the other
// way. Engine gives every pad it was handed no colour for its own default
// (engineDefaultPadColour), and its rekordbox import gives a palette colour a
// shade of its own (engineShadeOfPaletteColour). A pad cue or loop coming
// back in the default, or in the shade of the code already on that pad, brings
// no choice of the DJ's: the cue on that pad in `existing` keeps what it has,
// none included. A pad `existing` holds nothing on takes what Engine has.
// Someone who picked such a colour on purpose keeps the other side's colour:
// colour never decides a sync difference.
std::vector<CuePoint> keepColoursOverEngineOwn(std::vector<CuePoint> incoming, const std::vector<CuePoint> &existing);

// The cues a sync writes, with the source's typed names and chosen colours:
// where a plan only adds to what the target has, the other cues are the
// target's own, and one without a name there never saw the source's (#549).
// Before keepNamesAndColours(), which decides between the two.
std::vector<CuePoint> bringNamesAndColours(std::vector<CuePoint> written, const std::vector<CuePoint> &fromSource,
                                           double toleranceMs, bool sourceIsEngine);

// Whose name and colour a kept cue gets, where both sides have one of the
// DJ's own.
struct LabelsBrought
{
    bool name = false;  // true: the written cue's; false: the target's
    bool color = false;
};

// The cues a sync writes, with the names and colours of the cues it keeps
// (#549). A cue is kept where `onTarget` has it already: the same kind, the
// same pad, a loop for a loop, and the same place within `toleranceMs`.
// `brought` says for one written cue whether its own name and colour go over
// the ones there: they do where the DJ picked its side in a question. Without
// a typed name (isTypedCueName()) or a chosen colour it never does. A colour
// is chosen unless there is none, it is black, or it is Engine's default for
// the pad, on Engine's side (`targetIsEngine`, `sourceIsEngine`).
//
// The last step of a plan: nothing compares names or colours, so what it
// changes lists no track and settles none.
std::vector<CuePoint> keepNamesAndColours(std::vector<CuePoint> written, const std::vector<CuePoint> &onTarget,
                                          double toleranceMs, bool targetIsEngine, bool sourceIsEngine,
                                          const std::function<LabelsBrought(const CuePoint &)> &brought);

}  // namespace seabass::domain
