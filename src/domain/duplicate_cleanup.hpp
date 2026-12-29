// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <optional>
#include <utility>
#include <vector>
#include <string>
#include <vector>

#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// The rule that chose the survivor over another copy, in the order the
// planner applies them. The first three are about the audio; the
// rest only ever decide between copies that tie on all three, which for
// a re-exported file is the usual case -- byte-identical copies.
//
// Each tie-break after the audio is one a person can check on the page
// (which playlists, which path), so the choice can be explained rather
// than left to the catalog's order, which nobody can see. Only
// `Unbroken` falls back to that order, and only when two copies agree on
// every rule, path included.
enum class SurvivorRule {
    OnlyCopy,         // a group of one: nothing to choose between
    OnlyCatalogued,   // every other copy is a file no catalog lists
    Bitrate,          // higher bitrate
    Duration,         // longer (beyond the matching tolerance)
    FileSize,         // larger file
    MorePlaylists,    // identical audio; in more playlists
    ShorterPath,      // identical audio, as many playlists; shorter path
    PathOrder,        // ... and as long a path; the path that sorts first
    Unbroken,         // nothing tells them apart; the first one listed
    FileMissing,      // its file is not on the stick, the copy kept's is (#438)

    // Only ever for the group as a whole (survivorChosenBy), never for
    // one copy: the removed copies lost by different rules, and each
    // one's own is in removedBy.
    Mixed,

    // Only ever for one copy: the survivor is not better than it by any
    // rule. Lengths within the matching tolerance of a neighbour need not
    // be within it of each other, so with three or more copies the one
    // kept can have won through a third copy instead. Said rather than
    // explained away; the page shows the copies to compare.
    NotDirectly,
};

// What to do about one DuplicateGroup for the "Clean Up" feature: which
// copy to keep, which to remove, and what data the survivor should end
// up with so nothing already on either copy is lost.
struct DuplicateCleanupPlan
{
    DuplicateGroup group;
    Track survivor;               // the copy that would be kept
    std::vector<Track> toRemove;  // every other copy in the group

    // Why the survivor and not each copy in toRemove, in the same order:
    // the first rule on which the two differ. For the page to say, before
    // anything is removed, whether the copies really differ or a tie was
    // broken.
    std::vector<SurvivorRule> removedBy;

    // The rule every removed copy lost by, when they all lost by the same
    // one -- the usual case, and the one sentence a group can carry.
    // Mixed when they did not; OnlyCopy for a group of one.
    SurvivorRule survivorChosenBy = SurvivorRule::OnlyCopy;

    // Union of every copy's cues (via LocalRestorePlanner::mergeCues,
    // folded across the whole group), deduplicated -- what the survivor
    // should be written with so cleanup never loses a hot/memory cue
    // that only existed on a copy about to be removed.
    //
    // On the survivor's timeline: each removed copy's cues are moved by
    // that copy's shift first (removedShiftMs), and the survivor's own
    // cue still wins on a pad both have. A copy whose shift is unknown
    // contributes nothing here; see hasCuesOnUnalignedCopy.
    std::vector<CuePoint> mergedCuesForSurvivor;

    // Parallel to toRemove: what to add to that copy's cue positions to
    // put them on the survivor's timeline (DuplicateGroup::cueShifts,
    // through cueShiftBetween()). nullopt when the two could not be
    // lined up.
    std::vector<std::optional<double>> removedShiftMs;

    // Cues of the removed copies that, once moved onto the survivor's
    // timeline, would land before its start or past its end (more than a
    // second past the length its catalog records), and so are not merged.
    // Only the ones the merge would have added: a cue whose pad the
    // survivor already fills is no loss. More than none is a real loss,
    // and callers start such a group excluded, with its own reason.
    int cuesLeftOut = 0;

    // True when a copy about to be removed could not be lined up with
    // the survivor (its removedShiftMs is nullopt) and carries cues the
    // survivor lacks. Those cues are NOT merged -- there is no known
    // place on the survivor to put them, and a cue in the wrong place is
    // worse than none -- so removing the copy loses them. A sibling of
    // hasUnpreservableDataAtRisk below, with its own reason on the page:
    // callers default such a group to excluded the same way.
    //
    // "Lacks" is judged by comparing the two cue sets as they are, which
    // with an unknown shift can call a cue missing that the survivor
    // holds a little to one side. That errs towards holding the group
    // back, which is the direction to err in.
    bool hasCuesOnUnalignedCopy = false;

    // "Fill a gap" propagation, not a merge: if the survivor is missing
    // bpm/key/artwork and some other copy in the group has it, that
    // value carries forward. Unlike cues (which can legitimately exist
    // on multiple copies and all need keeping), a track has exactly one
    // bpm/key/artwork -- so this is only ever "use the one value that
    // exists" not "reconcile several". Each optional is set only when
    // the survivor itself lacks the field AND some other copy has it;
    // the matching *DonorSourceId names which track it came from (empty
    // if nothing was propagated for that field), since some writers
    // (rekordbox's PdbRowWriter, OneLibraryCueWriter) copy the donor's
    // own already-valid field reference directly rather than
    // re-deriving one from the parsed value alone -- see
    // pdb_row_writer.hpp's copyTrackFieldsIfMissing() for why.
    std::optional<double> bpmForSurvivor;
    std::string bpmDonorSourceId;
    std::optional<std::string> keyForSurvivor;
    std::string keyDonorSourceId;
    std::optional<std::string> artworkPathForSurvivor;
    std::string artworkDonorSourceId;

    // The survivor's key could not be read from export.pdb (Track::keyUnread,
    // #506) and a copy being removed has one: that may be the only key
    // that reads, and it goes with the copy. Callers start such a group
    // excluded, with its own sentence.
    bool keyUnreadOnSurvivor = false;

    // Play history is merged rather than filled: every copy was played in
    // its own right, so the survivor gets the copies' play counts added
    // up. Set only when some copy other than the survivor has a count, so
    // a group with nothing to add writes nothing. The last-played time is
    // the latest of any copy's, set only when that is later than the
    // survivor's own. Neither is ever a reason to hold a group back.
    std::optional<int> playCountForSurvivor;
    std::optional<std::chrono::system_clock::time_point> lastPlayedAtForSurvivor;

    // True when picking by quality (bitrate) and picking by length
    // (duration) disagree on which copy is "best" -- e.g. the
    // highest-bitrate copy is also meaningfully shorter than another
    // copy. This can be entirely intentional (a DJ keeping a
    // lower-quality, shorter edit for a specific piece of hardware), so
    // callers should default a group like this to *excluded* from a
    // bulk cleanup and let the caller build a UI-facing explanation from
    // group.tracks' own bitrate/durationSeconds/fileSizeBytes rather
    // than have the domain layer format human text.
    bool differs = false;

    // Distinct from `differs` above: true when two or more copies in
    // the group carry a genuinely different rating or comment -- neither
    // of which this planner (or any writer in this codebase) propagates
    // onto the survivor, unlike bpm/key/artwork above. Removing the
    // other copies would silently and permanently lose whichever value
    // didn't happen to land on the survivor.
    //
    // Play counts and last-played timestamps are not part of this: they
    // are merged onto the survivor (playCountForSurvivor), so nothing is
    // lost when they differ, and counting them made this flag fire on 36
    // groups where 2 was the honest number. A group where only the survivor has a value
    // (nothing to lose) or every copy already agrees is NOT flagged --
    // this is specifically "real, differing, unpreservable data is
    // about to be discarded", not "some copy has more metadata than
    // another". Callers should default a group like this to *excluded*
    // too, same as `differs`, but with different UI text: this is about
    // per-copy DJ data (usage/opinion), not encode quality.
    bool hasUnpreservableDataAtRisk = false;

    // True when the copies are not all in one file format (by extension,
    // in any case: FLAC beside MP3, but equally WAV beside AIFF). A DJ
    // may keep both on purpose, for a player that cannot read one of
    // them, so a group like this starts excluded like `differs`, with
    // its own reason. `fileFormats` names them, upper case, in
    // alphabetical order, for that reason to say.
    bool mixedFormats = false;
    std::vector<std::string> fileFormats;

    // The unreferenced files (Track::isUnreferenced) among `toRemove`,
    // split into the ones this plan would delete and the ones it refuses
    // to. `toRemove` keeps its meaning -- every copy that is not the
    // survivor -- but the two kinds of copy are removed by entirely
    // different acts: a catalogued copy loses a database row and its
    // file stays, while a stray file has no row to drop, so removing it
    // means deleting the file. That is irreversible and no catalog will
    // ever mention the file again, so it is accounted for here rather
    // than left for each caller to infer from a flag on a Track.
    //
    // A stray is held back when the group is flagged `differs` (the
    // copies may be different edits, so the file may not be a duplicate
    // at all) or when any copy in the group had an estimated duration
    // (see Track::durationIsEstimated: the grouping itself is then in
    // doubt, which is a stronger reason than the one file's own length
    // being uncertain -- a wrongly grouped estimate could equally make
    // the *other* copies look redundant).
    //
    // `hasUnpreservableDataAtRisk` deliberately does NOT hold these
    // back, and that is a decision rather than an oversight. It protects
    // a rating or comment that only one copy carries; a stray file has
    // no row and so carries neither, and can only ever be caught by the
    // flag because two *catalogued* rows in its group disagree with each
    // other. Deleting the file loses none of the data the flag exists to
    // protect. On a real 3-catalog stick the coupling held back 2 of 632
    // stray files over a disagreement neither was party to -- and 57 of
    // them before play counts stopped counting as data at risk, which is
    // the shape of the mistake rather than its current size. Callers
    // still default such a group to excluded for the row-level cleanup,
    // exactly as before.
    std::vector<Track> unreferencedFilesToDelete;
    std::vector<Track> unreferencedFilesHeldBack;

    // True when some copy to remove is written in a format the survivor
    // is NOT written in, so dropping its row there would leave that
    // format with no row for this recording at all.
    //
    // This state is already a defect before cleanup touches it. The
    // formats are one library written three times and are meant to list
    // the same tracks (see Track::catalogRows), so a survivor missing
    // from one of them means they have diverged. Cleanup's job is not to
    // repair that, but it must not deepen it: removing the doomed row
    // would take the recording out of that format entirely, leaving the
    // formats further apart than it found them.
    //
    // Removing a row repoints that format's playlists at the surviving
    // file, which needs the survivor to have a row there. Where it does
    // not, the alternatives are to strand the format or to rewrite the
    // doomed row to point at the survivor's file -- and that second one
    // is a different and much larger feature (no writer here adds or
    // repoints a row's file reference; see
    // docs/deduplication-roadmap.md).
    //
    // Unlike `differs` and `hasUnpreservableDataAtRisk`, this is not a
    // judgement call to default away from and let the DJ override: there
    // is no correct way to apply such a group yet, so callers must
    // refuse to stage it rather than merely unchecking it. Measured on a
    // real stick carrying all three formats it never fires -- 235
    // groups, all covered -- which is what makes holding affordable
    // insurance rather than a limitation anyone will meet.
    bool wouldStrandAFormat = false;

    // The removed copies whose file was not on the stick when the scan
    // looked, by path (#438): the copy kept is the best one whose file is
    // there. Their library entries go; no file is deleted for them, and
    // the save looks again that each is still gone.
    std::vector<std::string> missingFiles;
    // A copy among missingFiles carries cues the copy kept would gain (stray
    // 0:00 cues aside). Without its file it cannot be lined up by sound, so
    // those cues would be merged at a guess or lost: callers hold the group.
    bool cuesOnMissingCopy = false;
    // Which copy that is, the first found, and the library whose kept entry
    // lacks those cues ("rekordbox", "engine", "onelibrary"), so that what
    // the page says names them: with two files missing the cues can be on
    // either, and the gap in one library only (#438 S4). The library is
    // empty where only the folded cues of every library together tell it.
    std::string cuesOnMissingCopyFile;
    std::string cuesOnMissingCopyLibrary;
};

// Decides survivor/removal/cue-merge for one DuplicateGroup. Only
// meaningful for groups with 2+ tracks -- DuplicateTrackFinder::find()
// never produces fewer, but a 1-track (or empty) group is handled
// harmlessly (survivor is that track, nothing to remove).
class DuplicateCleanupPlanner
{
public:
    static DuplicateCleanupPlan plan(const DuplicateGroup &group);
    // The same, with the copies at `fileMissing` (indices into
    // group.tracks) never kept (#438): each goes, and missingFiles names it.
    // A copy no catalog lists is still never kept over a listed one; when
    // that or a missing file leaves no copy to keep, the plan removes
    // nothing.
    static DuplicateCleanupPlan plan(const DuplicateGroup &group, const std::vector<size_t> &fileMissing);
};

// Every catalog whose rows this plan's removals actually live in, in
// first-seen order and without repeats. Stray files contribute nothing:
// no catalog lists them, which is why they are strays.
//
// Applying a plan means removing all of these, and a caller that can
// write only some of them must refuse the whole plan rather than write
// the part it can. A file listed by three catalogs and removed from one
// leaves the other two pointing at audio the first no longer lists --
// the split state this feature exists to prevent, reached from the
// writing side instead of the planning side.
//
// Empty of anything beyond a track's own format until rows have been
// collapsed into files (application::collapseCatalogRows); until then
// each row is its own track and each plan touches one catalog.
// Also OneLibrary, when the kept copy has a row there and a copy leaving
// without one gives it something (oneLibraryGiftsFor(), #464).
std::vector<std::string> catalogsWrittenBy(const DuplicateCleanupPlan &plan);

// Whether a removed copy leaves with an export.pdb row and no OneLibrary
// row: what the kept copy's OneLibrary row then takes from it is its
// export.pdb row's, cues (mergedCuesFor()) and fields alike.
bool givesOneLibrary(const Track &removed);

// What the kept copy's OneLibrary row takes where it has none, whichever
// libraries the removed copies are listed in: the tempo, key and cover export.pdb's kept row ends up with
// after this Clean Up (#464), so the two Pioneer libraries agree. That is
// the row's own value, else what the plan fills it with from a donor's
// export.pdb row when `pdbTakesDonors` (a Clean Up from the rekordbox page;
// the only one that fills export.pdb); never a value of Engine's. Empty
// fields when the kept copy has no export.pdb row. Nothing when it has no
// OneLibrary row.
struct OneLibraryGifts
{
    double bpm = 0.0;
    std::string key;
    std::string artworkPath;
};
std::optional<OneLibraryGifts> oneLibraryGiftsFor(const DuplicateCleanupPlan &plan, bool pdbTakesDonors);

// What ONE catalog's writer has to do for this plan: which of that
// catalog's rows to remove, and which row id in that same catalog the
// removed rows' playlists should be repointed at.
//
// Every id here belongs to `format` and to no other. That is the whole
// point: a file collapsed across catalogs carries a different row id in
// each, and handing rekordbox's id to Engine's writer either does
// nothing or hits an unrelated row. Ids are read from Track::catalogRows,
// falling back to the track's own sourceId when its own format matches --
// an uncollapsed row is still that catalog's row.
struct CatalogWriteTargets
{
    // Empty when this catalog has no row for the survivor at all.
    std::string survivorSourceId;
    std::vector<std::string> doomedSourceIds;
};

CatalogWriteTargets writeTargetsFor(const DuplicateCleanupPlan &plan, const std::string &format);

// The track's row id in `format`: its catalogRows entry for that format
// on a collapsed file, its own sourceId when it is a row of that format,
// empty otherwise. A writer must never be handed a track's base sourceId
// for a format it was not read from: rekordbox and Engine both number
// rows densely from 1, so a wrong-format id silently hits another track.
std::string rowIdIn(const Track &track, const std::string &format);

// Every row id the track has in `format`, in catalogRows order; the same
// fallback to its own sourceId as rowIdIn(). More than one when a catalog
// lists the same file twice -- exportLibrary.db does, for 193 files on
// one real stick -- and removing a file means removing all of them, or
// the catalog still lists it.
std::vector<std::string> rowIdsIn(const Track &track, const std::string &format);

// The question is per catalog, and the answer now is too.
//
// This used to approximate, because CatalogRowRef carried a format and a
// sourceId and nothing else: it asked for the SHAPE in which a loss is
// possible (a doomed row with cues, in a catalog the survivor also has a
// row in) and accepted rewriting an unchanged cue set whenever that
// shape appeared. The rows' own cue sets ride along in CatalogRowRef
// now, so each catalog can be asked directly, and the two costs the
// approximation traded against each other both go away: no catalog is
// missed, and none is rewritten for nothing.
//
// Asked two ways by Clean Up: "any catalog" for the backup
// declaration, "this catalog" at each write site. They must stay that
// way round -- filesToBackup() declares on the any-catalog answer, so a
// site may write LESS than was declared but never more.
bool catalogNeedsMergedCues(const DuplicateCleanupPlan &plan, const std::string &format);

// What that write should contain: this catalog's own cues plus the ones
// the copies being removed from it carry. Not the cross-catalog union --
// writeHotCues() replaces a row's whole cue set, so handing every
// catalog the union moves cues that differ between catalogs on purpose.
std::vector<CuePoint> mergedCuesFor(const DuplicateCleanupPlan &plan, const std::string &format);

// Whether mergedCuesFor() would come out otherwise without the cues of
// toRemove[removed]: whether that copy gives any cue, or its place.
bool removedCopyGivesCues(const DuplicateCleanupPlan &plan, std::size_t removed, const std::string &format);

// Whether toRemove[removed], not lined up with the kept copy, carries cues a
// library's write would take from it if it were (stray 0:00 cues aside), so
// that they go with it: asked per library, each removed row's cues against
// the kept copy's row of that library, OneLibrary given a copy's export.pdb
// cues where it has no row there (givesOneLibrary()); the folded cues where
// nothing was folded. False for a copy that was lined up.
bool unalignedCopyLosesCues(const DuplicateCleanupPlan &plan, std::size_t removed);
// The same, saying where: the first library, in catalogsWrittenBy()'s
// order, whose write would take cues from that copy; the copy's own format
// where nothing was folded. Nothing where none would.
std::optional<std::string> libraryLosingCuesOf(const DuplicateCleanupPlan &plan, std::size_t removed);

// Whether the kept copy's export.pdb and OneLibrary rows are one cue source
// (Track::pioneerRowsShareAnalysisFile), so that mergedCuesFor() gives
// both libraries one list (#466); and whether it has both rows and the scan
// could not tell, so each library keeps its own list, which a save says.
bool sharesOneCueSource(const Track &survivor);
bool cueSourceUntold(const Track &survivor);
// With one cue source: each removed copy's OneLibrary hot cue whose pad
// that copy's own export.pdb row holds with another cue, which the merge
// drops (by the copy's index in toRemove, on that copy's timeline). For
// the save's log.
std::vector<std::pair<std::size_t, CuePoint>> oneLibraryCuesLostToOwnPdb(const DuplicateCleanupPlan &plan);

// How many cues this plan keeps that would otherwise leave with the
// copies being removed: distinct cues, not writes. A cue coming back
// into a track with both a rekordbox row and an Engine row is written to
// each and counted once, because the line a person reads says
// "cue(s) preserved" and a track does not gain two.
//
// The number a person is shown before deciding to include a group. It
// used to be mergedCuesForSurvivor.size() - survivor.cues.size(), the
// union comparison the write sites no longer use: on the shape that
// comparison cannot see (one catalog's row missing a cue another
// catalog's row has) it reports nothing preserved while the save writes
// one. Counting per catalog fixed that and overshot into counting one
// cue once per catalog; folding the catalogs' gains together keeps the
// first fix without the second fault.
//
// Not the count of writes coming. The save's item-count hint needs that
// one and asks catalogNeedsMergedCues() per catalog for it.
int cuesPreservedBy(const DuplicateCleanupPlan &plan);

// False when this catalog has rows to remove but no row for the survivor
// to repoint at. Removing them anyway would drop the doomed rows'
// playlist entries on the floor, or repoint them at an id this catalog
// does not have -- so a caller must refuse rather than write.
//
// This is the writer-side view of the same condition the planner already
// records as DuplicateCleanupPlan::wouldStrandAFormat. Two views rather
// than one because they answer different questions at different times:
// the flag says "this plan cannot be staged at all", once, over every
// format; this says "this particular catalog cannot be written", per
// format, and comes with the ids that catalog's writer needs. They must
// never disagree, and a test asserts they do not -- see
// duplicate_cleanup_test's case pairing them, which exists precisely so
// the two cannot drift apart.
//
// A named predicate rather than the condition spelled out at each call
// site, because getting it inside out writes exactly the damage the
// refusal exists to prevent, and silently.
bool canWriteWholeCatalog(const CatalogWriteTargets &targets);

// True when this catalog has nothing to do for this plan: no row to
// remove and no survivor row to merge cues onto. Distinct from
// canWriteWholeCatalog() returning false, which means there IS work and
// it cannot be done safely.
bool hasNoWork(const CatalogWriteTargets &targets);

}  // namespace seabass::domain
