// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "domain/cue_origins.hpp"
#include "domain/metadata_merge.hpp"
#include "domain/replaced_values.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// A track's backed-up beat grid and waveforms (#149), offered beside its
// cues, rating and comment as a choice of its own. Says which records go
// where; the bytes stay in the store until the save.
struct RestoreAnalysisOffer
{
    enum class Kind {
        // The stick has the newest backed-up analysis, or the backup none.
        Nothing,
        // No library on the stick has another: the analysis files, one of
        // them, or Engine's grid are gone.
        FillsAGap,
        // A library on the stick has another grid or overview waveform.
        Replaces,
        // There is one to put back, and it cannot be: `refusal` says why.
        Refused,
    };
    Kind kind = Kind::Nothing;
    std::string refusal;
    // Offered, the libraries of the track that are left out all the same:
    // the catalog format and why.
    std::vector<std::pair<std::string, std::string>> leftOut;
    // Neither the backup nor the stick has the detailed waveforms (the
    // .EXT): the overview and the grid go back alone.
    bool withoutDetailedWaveforms = false;
    // The grid is one Seabass's own analysis made.
    bool seabassGrid = false;
    // The name of the stick it was kept from, where that is another one.
    std::string otherStick;
    struct Part
    {
        std::string library;
        std::int64_t recordId = 0;
        // That record's content: an id can be given out again.
        std::string contentSha;
        // rekordbox and onelibrary: the .DAT the track's row names now.
        std::string analyzePath;
        // It has the .EXT, which is where rekordbox's cues go.
        bool cueFile = false;
    };
    std::vector<Part> parts;
    // Every Engine row of the file, where a part is Engine's.
    std::vector<std::int64_t> engineRows;
    // The audio file from the stick's root, "/Contents/...".
    std::string stickPath;
    // What the grid put back would do to the cue points set on today's
    // grid (#453), the worst of the parts: they stay on their beat
    // (GoesIn), one would end up off it, or that cannot be told. Then the
    // whole analysis stays, unless the person answers "Restore the grid
    // anyway" on the row (never Select All).
    // Measured against the cue points as the stick has them, and again
    // against those the same save leaves where the track's cues are
    // restored with the grid (...WithCues): every question takes the one
    // for what is staged, `cuesToo`.
    enum class OverCues { GoesIn, OffTheBeat, CannotTell };
    OverCues gridOverCues = OverCues::GoesIn;
    // OffTheBeat: how many cue points would end up off the beat.
    int cuesOffBeat = 0;
    OverCues gridOverCuesWithCues = OverCues::GoesIn;
    int cuesOffBeatWithCues = 0;
    // "Restore the grid anyway", and the question it answered: the finding
    // and the count the row said then. It stands only for that question
    // (answerHolds()): another finding asks again.
    bool gridOverCuesAnswered = false;
    OverCues answeredOverCues = OverCues::GoesIn;
    int answeredOffBeat = 0;

    bool offered() const { return kind == Kind::FillsAGap || kind == Kind::Replaces; }
    OverCues overCues(bool cuesToo) const { return cuesToo ? gridOverCuesWithCues : gridOverCues; }
    int offBeat(bool cuesToo) const { return cuesToo ? cuesOffBeatWithCues : cuesOffBeat; }
    // The answer, to the question the row asks now, `cuesToo` as staged.
    void answerGridOverCues(bool anyway, bool cuesToo)
    {
        gridOverCuesAnswered = anyway;
        answeredOverCues = anyway ? overCues(cuesToo) : OverCues::GoesIn;
        answeredOffBeat = anyway && answeredOverCues == OverCues::OffTheBeat ? offBeat(cuesToo) : 0;
    }
    // Whether the answer covers the question the row asks now: a grid that
    // goes in asks nothing, cannot be told is covered only by an answer to
    // cannot be told, and N cue points off the beat by an answer to as many
    // or more of them off it.
    bool answerHolds(bool cuesToo) const
    {
        if (!gridOverCuesAnswered) {
            return false;
        }
        switch (overCues(cuesToo)) {
        case OverCues::GoesIn:
            return false;
        case OverCues::CannotTell:
            return answeredOverCues == OverCues::CannotTell;
        case OverCues::OffTheBeat:
            return answeredOverCues == OverCues::OffTheBeat && offBeat(cuesToo) <= answeredOffBeat;
        }
        return false;
    }
    // As far as the answer went, for the save's own measure
    // (EngineAnalysisRestoreOptions::overCuesUpTo): an answer to cannot be
    // told knows no count.
    int answeredUpTo() const
    {
        return answeredOverCues == OverCues::OffTheBeat ? answeredOffBeat : std::numeric_limits<int>::max();
    }
    // What a save is told of the answer (RestoreBackedUpAnalysisChange::
    // setGridOverCuesAnswered()): nothing where it does not cover the
    // question the row asks now, else as far as it went.
    struct AnywayForSave
    {
        bool answered = false;
        int upTo = 0;
    };
    AnywayForSave anywayForSave(bool cuesToo) const
    {
        const bool holds = answerHolds(cuesToo);
        return {holds, holds ? answeredUpTo() : 0};
    }
    // Offered, and a tick of its own leaves it as it is: the person has not
    // answered the grid over cue points the row asks about now.
    bool leftOverCues(bool cuesToo) const
    {
        return offered() && overCues(cuesToo) != OverCues::GoesIn && !answerHolds(cuesToo);
    }
    // Put back, the set `analyzePath` names has its .EXT.
    bool bringsCueFile(const std::string &analyzePath) const;
};

// One stick track and what the store has to offer it.
//
// Each field group is decided separately, so a track whose cues conflict
// can still be given the comment it never had.
// `cues`, each one that is in `now` too (kind, pad and place) with the name
// and colour it has there, none included: they may be newer than the
// backup's (#281). Only what went with a write of Seabass's own
// (CuePoint::bareSeabassEntry) is taken from `cues`.
std::vector<CuePoint> withNamesAndColoursNow(std::vector<CuePoint> cues, const std::vector<CuePoint> &now, double toleranceMs);

struct MetadataRestoreProposal
{
    Track stickTrack;
    std::string storedId;   // the store row this came from
    std::string storedFrom; // the stick label the store last saw it on, for display
    // And that stick's identity, when the store recorded one. What the
    // restore page's stick picker keys on: two sticks called NO NAME is
    // the ordinary case, and a label alone would fold them into one.
    // Filled by the caller, like storedFrom, because the store keeps
    // where a row was last seen out of domain::Track on purpose.
    std::string storedFromLibraryId;
    // The stick the picker files this row under, when that is not simply
    // storedFromLibraryId: set by resolveRestoreSources() on a row whose
    // id the store never recorded (rows stored before it did default to
    // '') but whose label only one recorded stick carries. Empty
    // otherwise, and then restoreSourceKey() uses storedFromLibraryId.
    std::string resolvedLibraryId;
    // Set by resolveRestoreSources() on a row with a label but no id
    // whose label the store recorded for more than one stick: there is no
    // telling which of them it came from. Decided once, against the whole
    // store, and carried on the row, so it holds however many rows are
    // left after a save rather than being recounted from them.
    bool sourceIdNotRecorded = false;
    // The playlists the backup recorded this track in, from the stored
    // side. With the stick track's own playlists, what the restore
    // page's playlist picker narrows on (see proposalInRestoreScope).
    std::vector<std::string> storedPlaylists;
    // The cover the store copied for this track, absolute, on this
    // computer. From the stored side rather than the stick's, because
    // this row is showing what the store is offering -- and because the
    // case the whole page exists for is a stick that has lost the lot.
    std::string artworkPath;

    // The complete cue list to write, never a diff: every cue writer in
    // Seabass replaces a track's whole set, so anything less silently
    // drops what is already there.
    std::vector<CuePoint> cues;
    // Track::engineCues of the backup.
    std::vector<CuePoint> engineCues;
    // Track::datCues of the backup: the .DAT's list as it was when the
    // backup kept `cues`, for a restore onto a set whose .EXT is gone to
    // tell the hot cues the DJ moved since (#377). Nothing from a backup
    // that did not keep it.
    std::optional<std::vector<CuePoint>> datCues;
    // Track::datCuesFile of the backup: the analysis file datCues is of.
    std::string datCuesFile;
    enum class PadAnswer { Open, Rekordbox, Engine };
    PadAnswer answer = PadAnswer::Open;
    // How old the backup's cues are, which can be older than its rating.
    std::int64_t storedAt = 0;
    std::int64_t stickModifiedAt = 0;
    bool cuesOffered = false;
    // The stored side's Track::storedEngineCueShiftMs, with `cues`: they
    // came from Engine and carry this shift (0: Engine's own positions).
    // Nothing when they are on rekordbox's timeline. The restore moves
    // them by the shift the target's reader would add minus this.
    std::optional<double> cuesEngineShiftMs;
    // The stick already has cues and they are not the stored ones.
    // Whether the offer was made anyway is cuesOffered: the merge rule
    // decides, and a conflict the stored side won is both a conflict and
    // an offer. Kept apart so the row can say "replaces 4" rather than
    // presenting a replacement as a gap being filled.
    bool cuesConflict = false;
    // Offered, though it is not known whether they are newer than the
    // stick's (Weighed::unsure, #658). See orderUnknown().
    bool cuesUnsure = false;
    // Within which a cue of one side is a cue of the other.
    double cuesToleranceMs = 0.0;
    // The headline case: the stick has no cues at all for this track and
    // the store has some. Unambiguous, and what a re-export leaves
    // behind.
    bool cuesFillAGap = false;
    // Where the DJ first put the cues Seabass moved, as the backup has it
    // for this file (#149); goes back with the cues the stick's own
    // record says nothing of. Filled by the caller.
    std::optional<BackedUpCueOrigins> cueOrigins;

    std::optional<int> rating;
    bool ratingOffered = false;
    bool ratingConflict = false;
    bool ratingUnsure = false;

    std::string comment;
    bool commentOffered = false;
    bool commentConflict = false;
    bool commentUnsure = false;

    // The genre to write, "" for none (#368), into Engine alone: a
    // rekordbox or OneLibrary restore ignores it. Set by Sync after
    // Rekordbox Export, and by planMetadataRestore() only to fill a gap:
    // Engine's row has none and its genre could be read, the backup has
    // one, and rekordbox has none or the same one (sameGenre), whose very
    // spelling is then written so the libraries agree byte for byte.
    std::string genre;
    bool genreOffered = false;
    // The backup has a genre Engine lacks, and one of rekordbox's libraries
    // has another one: nothing is offered, as bringing rekordbox's is Sync's.
    bool genreToSync = false;

    // Apart from the fields above: filled in, and offered, only once the
    // person chooses beat grids and waveforms.
    RestoreAnalysisOffer analysis;

    // The rekordbox and OneLibrary rows (rowKey()) whose analysis file for
    // cues, the .EXT, is not on the stick, or whose unread cues are in files
    // no writer takes (cut short): no cues can be written there
    // unless the same save brings it back. Filled by the caller, which can
    // look.
    std::set<std::string> cueFileGone;
    // The cues are for these rows alone (rowKey()); empty: for every row.
    // See offerCuesWhereLost() and keepNewerCuesElsewhere(); also the rows
    // whose cues could not be read.
    std::set<std::string> cuesOnlyTo;
    // offerCuesWhereLost() offered them: they go when the analysis does.
    bool cuesOfferedWithAnalysis = false;
    // The rows `analysis` brings the lost cue files back for (rowKey()).
    std::set<std::string> rowsCuesComeBackTo() const;
    static std::string rowKey(const CatalogRowRef &row) { return row.format + ":" + row.sourceId; }

    // The libraries on the stick that could not be read, by format (#661).
    std::set<std::string> librariesUnread;
    // Takes them in; call once, after planMetadataRestore(), which sees only
    // the rows that did read. With OneLibrary among them a track DeviceLibrary
    // lists is offered no cues, no rating and no comment: they go into
    // OneLibrary too, over its own should it be readable again at the save, and
    // stop the save where it is not.
    void leaveOutUnread(const std::vector<std::string> &formats);
    // Whether one of them may have something newer than what is offered here.
    // Listed, and for the person to tick: Select All leaves it.
    bool cannotCompare() const { return !librariesUnread.empty() && offersAnything(); }

    // Cues, rating or comment: what there is to restore. Whether it can be
    // is metadataGoes().
    bool offersAnything() const { return cuesOffered || ratingOffered || commentOffered || genreOffered; }
    // A rekordbox row's write goes into OneLibrary too, so a OneLibrary row
    // beside one is never written by itself.
    bool writesRow(const CatalogRowRef &row) const;
    // Whether the cues can be written to `row`; `withAnalysis`: with the
    // beat grid and waveforms restored in the same save.
    bool cuesGoTo(const CatalogRowRef &row, bool withAnalysis) const;
    // The whole list a library gets, the one place it is made: `cues`, with
    // the DJ's answer on padsThatDiffer(), and every cue the library has now
    // that the backup has no cue for; for Engine the backup's `engineCues`
    // where there is room. A restore never takes away, moves or shortens a
    // cue but for the backup's on that pad, which cuesReplaced() tells of, or
    // by that answer (#280, #282). From Engine only with rekordbox's same one.
    // What Engine lacks on a pad stays out where rekordbox keeps another there.
    std::vector<CuePoint> cuesFor(const std::string &format, const std::string &sourceId = {}) const;
    // Whether the offer is for `row` and changes it.
    bool takesCues(const CatalogRowRef &row) const;
    // The cues `row` has, without strays, on the timeline of `cues`.
    std::vector<CuePoint> cuesNow(const CatalogRowRef &row) const;
    // Whether DeviceLibrary or OneLibrary has `cue` now, at that very place.
    bool rekordboxHas(const CuePoint &cue) const;
    // The cues this takes away, in the library that loses the most; not
    // those on a pad still in question.
    std::vector<CuePoint> cuesReplaced() const;
    // What of the stick goes when this track is ticked (#463). `cues` counts
    // Engine's and loops too, cuesReplaced() with them; a play count is never
    // restored. `conflict`: there is something in it but for cues on pads
    // the DJ chose a side for, so Select All leaves the track.
    // The rating and the comment are each library's own, but for
    // DeviceLibrary's comment, which stays.
    ReplacedValues replaced(bool withAnalysis) const;
    // Whether it is not known if something of this is newer than what the
    // stick has: the row says so, and only a tick by hand restores it (#658).
    bool orderUnknown() const;
    // How many cues that stay in `row` get another name, or lose theirs.
    int namesReplacedOn(const CatalogRowRef &row) const;

    // A pad that Engine, on the stick or else in the backup, has elsewhere
    // than the backup's `cues`, or than rekordbox now where rekordbox's is
    // not the backup's; not where a rekordbox library has Engine's (#282).
    // Seabass never picks: no cues are written until `answer`. The two places
    // are the choice: one goes to every library, and only `engine` leaves
    // Engine for it.
    struct PadDifference
    {
        CuePoint rekordbox;  // what rekordbox has there now, else the backup's
        CuePoint engine;
        bool fromRekordbox = false;  // `rekordbox` is known to be rekordbox's
    };
    std::vector<PadDifference> padsThatDiffer() const;
    // The backup's hot cues that stay out of Engine because rekordbox keeps
    // another cue on their pad and Engine has none there, so the row can
    // say "Pad 3 stays empty in Engine: rekordbox has another cue there".
    std::vector<CuePoint> cuesKeptOutOfEngine() const;
    bool padsOpen() const;
    // Whether the backup's cues win over those rekordbox's libraries have
    // themselves; Engine's do not count for them (#280).
    bool rekordboxTakesCues() const;
    // The longest list any library gets, and its length.
    std::vector<CuePoint> cuesShown() const;
    int cuesWritten() const { return static_cast<int>(cuesShown().size()); }
    bool metadataGoes(bool withAnalysis) const;
    // As metadataGoes(), leaving the genre out (#368).
    bool metadataGoesBesidesGenre(bool withAnalysis) const;
    // Whether one tick on the row brings its beat grid and waveforms along
    // (`ticked`: they are ticked already): only where they fill a gap and
    // the cues can go nowhere without them. A grid that replaces the
    // stick's is the DJ's to tick, and one nobody's cues need is not asked
    // for; a genre to restore changes neither (#368).
    bool analysisComesAlong(bool ticked) const;
    // The proposal as staged on `row`: the cues only where they go to it,
    // the genre only on Engine's (#368). Nothing to stage where it then
    // offers nothing.
    MetadataRestoreProposal forRow(const CatalogRowRef &row, bool withAnalysis) const;
    // Whether ticking the row's cues, rating and comment does anything with
    // the beat grid ticked or not (`analysisTicked`). Cues may bring along
    // one that fills a gap, never one that replaces another: that is the
    // DJ's to tick first.
    bool metadataCanBeTicked(bool analysisTicked) const
    {
        return metadataGoes(analysisTicked || analysis.kind == RestoreAnalysisOffer::Kind::FillsAGap);
    }
    // The row's tick is its cues', rating's and comment's; otherwise it is
    // its beat grid's, or there is nothing to tick.
    bool ticksMetadata() const { return metadataGoes(analysis.offered()); }
    bool tickable() const { return ticksMetadata() || analysis.offered(); }
    // A library that lost its analysis files lost its cues with them, also
    // where another still has the same ones and the file has "its" cues.
    // Offers the backup's to the rows `analysis` brings the files back for.
    // Not where the cues the stick still has differ from the backup's.
    void offerCuesWhereLost();
    // Cues offered to every row by a later read of the stick than the one
    // the page's list is from (#574): kept for the rows that lost them with
    // the analysis files `analysis` brings back, and for no other. A row
    // that still has its files keeps the cues it has now. None offered where
    // no row lost them. An offer for named rows (cuesOnlyTo) keeps those, and
    // the rows that lost theirs join them.
    void keepCuesOnlyWhereLost();
    // Takes in the cues of `later`, the same track by a later read of the
    // stick (#574), after its keepCuesOnlyWhereLost(). Its rows join those
    // the cues are offered to already, and what each library has of cues is
    // from that read too: cues that went with a lost file are not there to
    // be replaced or to differ. The rows' ratings and the like stay as the
    // list saw them, which a save compares with what it finds.
    void joinCuesOf(const MetadataRestoreProposal &later);
    // Without the analysis: the cues offered are those from before
    // joinCuesOf(), and none where they came with the analysis alone.
    void dropCuesOfTheAnalysis();
    // As it was before joinCuesOf(), for dropCuesOfTheAnalysis().
    std::shared_ptr<const MetadataRestoreProposal> beforeJoin;
    // A library whose cue file is gone shows no cues, so one another library
    // has and the backup has not may be newer (#274): the cues are then for
    // the rows in `cueFileGone` alone. Call once that is filled.
    void keepNewerCuesElsewhere();
    // Whether the cues go over a rekordbox or OneLibrary list that could not
    // be read: what it holds is not known, so it may be newer.
    bool replacesUnreadCues(bool withAnalysis) const;
    // How many cues the write would add, for a sentence a person reads.
    int cuesAdded() const;
    // The cues a row has now, as scanned. Its ones in the first second stay
    // under a restore (writtenOverStartCues()).
    std::vector<CuePoint> cuesNowOn(const std::string &format, const std::string &sourceId) const;
    // How many of those the stored cues go over, in the library where it
    // is the most.
    int startCuesReplaced() const;
};

// Pairs each stick track with its stored copy and works out what a
// restore would put back.
//
// Matching is domain::matchTracks() unchanged: artist and title, falling
// back to filename, guarded by length. Neither side carries a filePath
// the other could match -- MetadataStore::readAll leaves it empty on
// purpose -- so the path branch never fires and never should. The store
// outlives the stick it was filled from, which is exactly the case a
// path cannot survive: a re-export renames folders and a track bought
// again lands somewhere else entirely, while artist and title travel
// with the recording.
//
// What is offered is decided per field by the shared merge rule
// (domain/metadata_merge.hpp), the same one the backup direction uses,
// with the two sides swapped. `stickModifiedAt` is when this stick's
// catalogs were last written, in seconds since the epoch (0 if unknown);
// the stored side brings its own Track::datesOfFields(). Where the two do
// not tell which is newer, a value is offered as unsure, but not to one of two
// copies of a song whose other copy has the very value backed up: they differ
// on the stick, and the row would come back at every look.
//
// `sameGenre` is application::sameGenre, by which two genres are one (#368);
// unset, every other spelling is another genre.
//
// Returns only proposals that offer something. A track already carrying
// everything the store has is not a decision anyone needs to make.
// An Engine streaming link on the stick is never one: it has no catalog
// row to write, and the store never takes one in either.
//
// `everyMatch`: the pairs that offer nothing too, for a caller that has
// something else to offer them (RestoreAnalysisOffer). Those whose cues are
// the stick's carry them all the same (offerCuesWhereLost()).
//
// `pathKey` is application::normalizedPathKey (#474): a backed-up genre is
// not offered to a stick track that another stick track took the same
// backed-up track with under the same key (twin files, "Café" with é as
// one character and as e plus an accent, which a backup that keeps no path
// cannot tell apart), nor to one whose rows the stick could not tell from
// another file's (spellingUnsure). A song on the stick twice under paths no
// key folds into one is offered it on both. Unset, every second taker
// counts as a twin: none of them is offered the genre.
using PathKeyOf = std::function<std::string(const std::string &)>;
std::vector<MetadataRestoreProposal> planMetadataRestore(const std::vector<Track> &stickTracks,
                                                          const std::vector<Track> &storedTracks,
                                                          std::int64_t stickModifiedAt, bool everyMatch = false,
                                                          const GenreSame &sameGenre = {},
                                                          const PathKeyOf &pathKey = {});

// ---- narrowing a restore to one stick's backup, or one playlist ------
//
// The restore page offers the same two pickers the backup page has: which
// stick's backup to restore from, and which playlist. They narrow what a
// restore WRITES, not only what the list shows: Select All stages what
// is in scope, and changing the scope unstages what falls outside it, so
// the save writes exactly the in-scope tracks that are ticked. These are
// the functions that decide "in scope", in one place, so the page, the
// counts and the staging cannot disagree about it.

// A stick the backup came from, as the picker keys it: the library id
// the store recorded, or the label when it recorded none. Prefixed so a
// label can never collide with an id. Never empty, because an empty
// key is MetadataRestoreScope's "every stick": a row the store knows
// neither for is keyed "unknown", which no "id:" or "label:" key can
// spell, and is a stick of its own in the picker. Keyed empty, picking
// it selected every stick, and the picker showed it while every stick
// was in scope.
//
// Rows are keyed as they were resolved by resolveRestoreSources(), which
// the page runs once over every proposal a scan hands it.
std::string restoreSourceKey(const MetadataRestoreProposal &proposal);

// One stick whose rows are only partly stamped with its library id is
// one stick. The store has recorded a stick's id only since it learned
// to, so a stick backed up before and after that has some rows carrying
// the id and older ones carrying only the label. Keyed apart, it showed
// as two picker entries and picking either restored part of the stick.
//
// So a row with a label but no id joins the stick recorded WITH an id
// under that label, when exactly one such stick exists in the store (it
// sets resolvedLibraryId). `recordedIdsByLabel` is every library id the
// store recorded under each label, over ALL its rows, not only the ones
// that became proposals: a second stick of the same name with nothing to
// offer this stick is still a stick the unstamped row may have come from.
// When several exist -- two sticks both called NO NAME, the ordinary case
// -- there is no telling which one an unstamped row came from, so those
// rows stay a source of their own and are marked sourceIdNotRecorded,
// which restoreSources() passes on for the page to say so. A row with
// neither id nor label stays "unknown".
using RecordedIdsByLabel = std::map<std::string, std::set<std::string>>;
// Gives each of `withoutId`, a name on rows from before the id was recorded,
// the ids of every name it can be an older spelling of (#660). More than one
// id in all, and resolveRestoreSources() says that it is not known.
void addIdsOfRenamed(RecordedIdsByLabel &recordedIdsByLabel, const std::set<std::string> &withoutId,
                     const std::function<bool(const std::string &old, const std::string &name)> &mayBe);
void resolveRestoreSources(std::vector<MetadataRestoreProposal> &proposals,
                           const RecordedIdsByLabel &recordedIdsByLabel);

// Every playlist a proposal is in: the backup's record of it and the
// stick's own, once each. Both, because a restore goes to whichever
// stick is in front of you, whose playlists may have been rebuilt since
// the backup, and a DJ asking for "Warm Up" means the playlist of that
// name wherever it is recorded.
std::vector<std::string> restorePlaylistsOf(const MetadataRestoreProposal &proposal);

struct MetadataRestoreScope
{
    std::string sourceKey;  // restoreSourceKey() of one stick; empty = every stick
    std::string playlist;   // one playlist name; empty = every track
};

bool proposalInRestoreScope(const MetadataRestoreProposal &proposal, const MetadataRestoreScope &scope);

// One entry of the stick picker: a stick the backup holds proposals
// from, and how many. Sorted by label, then key, so the picker does not
// reorder itself between two scans of one stick.
struct MetadataRestoreSource
{
    std::string key;
    std::string label;
    int proposalCount = 0;
    // Keyed by label alone although sticks WITH a recorded id carry the
    // same label: rows the backup could not tie to either of them. The
    // page says so, since a label and a count alone would read as one
    // more stick of that name. Read from the rows' sourceIdNotRecorded.
    bool idNotRecorded = false;
};
std::vector<MetadataRestoreSource> restoreSources(const std::vector<MetadataRestoreProposal> &proposals);

// Every playlist among the proposals from `sourceKey` (empty = every
// stick), with how many proposals each holds. Counted over proposals,
// not over tracks on the stick: the number beside a playlist is how many
// tracks picking it would restore.
std::map<std::string, int> restorePlaylistCounts(const std::vector<MetadataRestoreProposal> &proposals,
                                                 const std::string &sourceKey);

}  // namespace seabass::domain
