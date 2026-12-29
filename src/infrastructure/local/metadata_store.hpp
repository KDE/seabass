// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/library_reader.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/replaced_values.hpp"
#include "domain/track.hpp"
#include "infrastructure/local/analysis_backup.hpp"

struct sqlite3;

namespace seabass::infrastructure::local
{

// Where a batch of tracks came from, so a stored row can say which stick
// it was last seen on.
struct MetadataSource
{
    std::filesystem::path stickRoot;  // to reduce absolute paths to stick-relative ones
    std::string libraryId;            // application::StickIdentity::libraryId()
    std::string stickLabel;           // for display only
    // application::StickIdentity::strongId(), empty when the stick has none:
    // what each value taken from it is recorded as coming from. libraryId is
    // no such thing: without a UUID it is the label and the capacity.
    std::string strongId;
    // When this stick's catalogs were last written, in seconds since the
    // epoch, 0 when it is not known: then, and where the dates do not tell
    // which is newer, only what replacesAsShown has is replaced (#658).
    // The merge rule's last step needs a date for the incoming side, and a catalog file's mtime is
    // the only one a stick offers: cues live in the catalog databases,
    // so editing a cue touches that file and nothing else. Per-stick
    // rather than per-track, because nothing finer than that exists.
    std::int64_t catalogModifiedAt = 0;
    // Every track read from the stick, staged or not; empty when the
    // tracks handed to store() are the whole stick. store() needs it to
    // tell whether a key names one track or two, and that is a fact about
    // the stick, never about which of its tracks were ticked: counted over
    // the batch, a copy whose length cannot be read merged into its
    // recording's row when stored alone and got a row of its own when
    // stored beside the other copy, so the backup list never settled.
    std::vector<domain::Track> wholeStick;
    // A library of the stick did not read, so a key can name another track
    // that is not in wholeStick (#647): one without a length lands on no row
    // by its key alone.
    bool libraryUnread = false;
    // What each track handed to store() was shown to replace (#460), by its
    // place in the list; empty where nothing was shown. The store may have
    // changed since: a track that would replace more is left alone.
    std::vector<domain::ReplacedValues> replacesAsShown;
};

struct MetadataBackupSummary
{
    int tracksSeen = 0;
    int tracksAdded = 0;
    int tracksUpdated = 0;
    // At least one authored field differed and the merge rule kept the
    // stored copy. Counted per track, not per field.
    int tracksSkipped = 0;
    // Already stored and nothing incoming was new.
    int tracksUnchanged = 0;
    // Nothing to recognise the row by later: no artist and title, and
    // no filename either, or a streaming link that names no file on any
    // stick. Not an error, and counted separately so the totals add up.
    int tracksWithoutIdentity = 0;
    int cuesStored = 0;
    // Cues at 0:00 the preference ignores (domain::isJunkCue), left out of
    // the store on the way in. Counted so the summary can say so.
    int cuesAtStartLeftOut = 0;
    // The store's row of each track handed in, by its place in the list;
    // 0 for one not stored (no identity, or a run cancelled before it).
    // What a run keeps beside the row (the analyses, #149) is keyed on it.
    std::vector<std::int64_t> rowIds;
    // The places in that list of the tracks left as they are, because they
    // would have replaced more than MetadataSource::replacesAsShown.
    std::vector<std::size_t> leftAlone;
    int artworkFilesAdded = 0;
    std::uint64_t artworkBytesAdded = 0;
    // Covers that are there but did not read whole (#296), each saying
    // what happened and what to do. None of them was kept.
    std::vector<std::string> artworkProblems;
    bool cancelled = false;
};

// One row as the browse view needs it: enough to render a line without a
// second query, and no cues (those are fetched for the one row a user
// opens, not for the page they scroll past).
struct StoredTrack
{
    std::int64_t id = 0;
    std::string relativePath;
    std::string filename;
    std::string title;
    std::string artist;
    double durationSeconds = 0.0;
    double bpm = 0.0;
    std::string key;
    std::optional<int> rating;
    std::string comment;
    std::optional<int> playCount;
    std::string lastPlayedAt;
    // Absolute path to the copied cover image, empty when there is none.
    std::string artworkPath;
    std::string stickLabel;
    std::string sourceFormat;
    std::string updatedAt;
    int cueCount = 0;
    int playlistCount = 0;
};

// The DJ's own work, kept on this computer instead of only on a stick
// that gets reformatted. See docs/metadata-backup-plan.md for what is
// stored and why, and for the matching rules.
//
// Backed by SQLite, which libdjinterop already requires, so this adds no
// dependency. Cover art is not in the database: images are copied to
// artworkDir() under their own SHA-256, and the row keeps the hash. A
// library where 1500 tracks share 300 covers stores 300 files, and a
// re-run never writes an image twice.
//
// Implements LibraryReader so the store can be matched against a stick
// with the same domain::matchTracks() used for rekordbox<->Engine sync.
// One matcher, not two.
class MetadataStore : public application::LibraryReader
{
public:
    // Defaults to ~/Seabass/metadata/metadata.db, creating the schema on
    // first use. An explicit path is accepted for tests, and artwork then
    // lives in an "artwork" directory beside it.
    explicit MetadataStore(std::filesystem::path databasePath = defaultDatabasePath());

    // Whether store() could take in the cover at `path`: a file with
    // something in it. A catalog can name a cover the stick no longer
    // holds, and a plan that offered it would offer it on every run,
    // because store() finds nothing to copy and the row never gets one.
    static bool canTakeArtwork(const std::string &path);
    ~MetadataStore() override;

    MetadataStore(const MetadataStore &) = delete;
    MetadataStore &operator=(const MetadataStore &) = delete;

    // Every stored track, as domain tracks, for matching. format is
    // "metadata-store" and sourceId is the row id as text, so a caller
    // can get back to the row a match came from.
    std::vector<domain::Track> readAll() override;

    // Reads `tracks` into the store. Only ever writes here, never to the
    // stick they came from.
    //
    // Where a track is already stored and the two copies disagree, the
    // shared merge rule decides per field (domain::metadata_merge.hpp):
    // a blank is filled, more cues wins, otherwise the later edit wins.
    // There is no policy argument, because there is no longer a question
    // to put to the user.
    //
    // Tracks with no authored data at all (no cues, no rating, no
    // comment, no play count) are still stored: the browse view is a
    // record of what was on the stick, and a track with nothing on it
    // today may be worth annotating tomorrow. What is skipped is a track
    // with no resolvable file path, which has no key to be found again by.
    MetadataBackupSummary store(const std::vector<domain::Track> &tracks, const MetadataSource &source,
                                 application::ProgressReporter &progress,
                                 const application::CancellationToken &cancel);

    // The stored row of each of `tracks`, by its place in the list, as
    // store() would find it (0: none yet, or nothing to find it by).
    // Reads only. A Metadata Backup run keeps the analyses of every
    // stored track on the stick (#149), not only of the tracks it stored.
    std::vector<std::int64_t> rowIdsFor(const std::vector<domain::Track> &tracks, const MetadataSource &source);

    // Removes stored tracks, and the cues, playlist rows and artwork
    // references that hang off them, by row id. Returns how many rows
    // actually went.
    //
    // The copied cover images are deliberately left on disk: several
    // rows can share one file under its hash, so deleting alongside a
    // row would need a reference count this store does not keep, and an
    // orphaned image costs disk space while a wrongly deleted one costs
    // a cover on a track that still exists.
    int removeTracks(const std::vector<std::int64_t> &trackIds);

    // ---- browse -------------------------------------------------------
    // `search` matches title, artist or filename, case-insensitively;
    // empty matches everything. Ordered by artist then title. Paged in
    // SQL rather than in the caller, so showing twenty rows costs twenty
    // rows.
    std::vector<StoredTrack> browse(const std::string &search, int limit, int offset);
    int trackCount(const std::string &search = "");
    std::vector<domain::CuePoint> cuesFor(std::int64_t trackId, const std::string &table = "cues");
    std::vector<domain::CuePoint> engineCuesFor(std::int64_t trackId, const std::vector<domain::CuePoint> &cues, double bpm);
    // Track::datCues as kept (#377): nothing for a track whose .DAT list
    // was not kept. `analysisFile`, if given, gets Track::datCuesFile.
    std::optional<std::vector<domain::CuePoint>> datCuesFor(std::int64_t trackId, std::string *analysisFile = nullptr);
    std::vector<domain::PlaylistMembership> playlistsFor(std::int64_t trackId);

    // Which stick each stored row was last seen on, by row id.
    //
    // A separate query rather than a field on the Track readAll()
    // returns: "last seen on RV2" is something to show a person, not
    // something any matching or merging decision may turn on, and
    // domain::Track is the type those decisions are made against.
    // Keeping it out of there is what stops it being used for one.
    std::map<std::int64_t, std::string> stickLabelsByTrackId();

    // The same, with the stick's identity beside its label: what Restore
    // Metadata's stick picker keys on, because two sticks both called NO
    // NAME are two sticks. Same rule as above, and for the same reason
    // not on domain::Track. A row that recorded neither is left out.
    struct StickSource
    {
        std::string libraryId;
        std::string stickLabel;
    };
    std::map<std::int64_t, StickSource> stickSourcesByTrackId();

    // Which stick each value of a row was taken from (#460), by the
    // Track::sourceId readAll() gives. The two above say where the row was
    // seen last, which is not where its values came from. A row nothing is
    // known of is left out. Not on domain::Track either, as no merge rule
    // may turn on it.
    std::map<std::string, domain::ValueOrigins> valueOriginsBySourceId();
    // The same with the stick of `strongId` (MetadataSource::strongId) as the
    // one that asks.
    domain::KnownOrigins knownOriginsFor(const std::string &strongId);

    // Total bytes of copied cover art, for the page that has to say what
    // this feature costs on disk.
    std::uint64_t artworkBytesOnDisk() const;

    // ---- beat grids and waveforms (#149) ------------------------------
    //
    // Each different analysis of a library seen for a stored row is a
    // record (table analyses), never overwritten: a backup taken after
    // Analyse again or Copy Beat Grids replaced the DJ's grid must not cost
    // the grid an earlier backup kept. Its parts (each analysis file, or
    // Engine's columns) are files under analysisDir(), deflated, named by
    // the SHA-256 of their bytes (table analysis_parts says which record
    // names which), so a part is written once however many tracks, sticks
    // and runs carry it. Added to the schema without a version of its own:
    // a store an older Seabass wrote gains the tables, and an older Seabass
    // opening this one leaves them alone.

    // What keeping analyses did.
    struct AnalysisIntake
    {
        // A record the store did not hold yet (an analysis it holds already
        // only has its turn moved: it is the newest again), and how many.
        bool added = false;
        int recordsAdded = 0;
        // Files written under analysisDir(), and their bytes on disk; of
        // them, files that were there and did not read back as their name
        // says, written again.
        int filesAdded = 0;
        std::uint64_t bytesAdded = 0;
        int filesRepaired = 0;
        // Analyses not kept at the commit, each named: a row taken out of
        // the store since the run read it, or a part another run's sweep
        // took away between the read and the commit. The rest are kept.
        int recordsLeftOut = 0;
        std::vector<std::string> leftOut;
    };

    // One run's analyses, kept together: each part is written as it comes
    // (not yet made durable), and commit() makes every part durable at
    // once (one flush of the filesystem, else one per file) and then
    // writes every record in one transaction. Parts written by a run that
    // is not committed, or whose commit fails, and that no record names,
    // are taken away again. Memory holds only the records' names, never
    // the parts.
    class AnalysisRun
    {
    public:
        explicit AnalysisRun(MetadataStore &store);
        ~AnalysisRun();
        AnalysisRun(const AnalysisRun &) = delete;
        AnalysisRun &operator=(const AnalysisRun &) = delete;

        // `sourceStamp`: what the run compares next time to tell the files
        // unchanged (anlzSetStamp()), kept with the record.
        void add(std::int64_t trackId, const BackedUpAnalysis &analysis, const std::string &sourceStamp = {});
        // A record whose row is not stored any more, or one of whose parts
        // is gone, is left out and named (AnalysisIntake::leftOut). Throws
        // where a part cannot be made durable or the database cannot be
        // written; nothing of the run is then kept.
        AnalysisIntake commit();
        std::size_t pending() const;

        // For tests only: called with a part's path once its temporary is
        // written (`moved` false) and again once it is renamed into place
        // (`moved` true), where another run may come between. Empty to
        // clear.
        static void setPartHookForTests(std::function<void(const std::filesystem::path &part, bool moved)> hook);
        // For tests only: called with a part's folder each time the run
        // asks the filesystem to make it. Empty to clear.
        static void setFolderHookForTests(std::function<void(const std::filesystem::path &folder)> hook);

    private:
        struct Pending;
        std::filesystem::file_time_type writePart(const std::filesystem::path &path, const std::string &file);
        void dropUnnamedParts();
        MetadataStore &m_store;
        std::vector<Pending> m_pending;
        std::vector<std::filesystem::path> m_written;
        std::vector<std::string> m_writtenShas;
        // Each written part's modification time as this run left it: one
        // another run has touched since (it names it too) is not taken.
        std::vector<std::filesystem::file_time_type> m_writtenTimes;
        // Each part this run has written or found whole: its file's size.
        std::map<std::string, std::uint64_t> m_checked;
        // The part folders this run has made or found: 256 at most, for
        // thousands of parts, and asking takes milliseconds each on Windows.
        std::set<std::filesystem::path> m_folders;
        AnalysisIntake m_intake;
        bool m_committed = false;
    };

    // One record kept. `rowTempo`, `audioBytes` and the mark are in the
    // record's identity: the same files with another tempo or for another
    // encoding of the audio are another record. A record kept while the
    // audio's size was not known (0) takes the size on the first run that
    // knows it.
    AnalysisIntake storeAnalysis(std::int64_t trackId, const BackedUpAnalysis &analysis,
                                 const std::string &sourceStamp = {});

    // A record read back: Damaged where a part is missing or does not read
    // back as its name says (`error` says which); never an older record in
    // its place. Unavailable where the tables are a newer Seabass's
    // (analysisTablesFromNewerBuild()).
    struct AnalysisLookup
    {
        enum class Status { None, Found, Damaged, Ambiguous, Unavailable };
        Status status = Status::None;
        BackedUpAnalysis analysis;
        std::string error;
        // The record, for analysisRecord(); 0 without one.
        std::int64_t recordId = 0;
    };
    // The record analysisFor() would give, without its parts read.
    struct AnalysisRecord;
    // Whether the stick still has the file a stickFileOf() key names; the
    // caller answers from the stick's own file list (the key is folded,
    // so it is no path to stat on a case-sensitive filesystem).
    using StickFilePresent = std::function<bool(const std::string &stickFileKey)>;
    // Whose records to look at. `stick`: the stick being restored; its own
    // record comes first, where it has one for the audio file's size, then
    // the newest of any stick (a lost stick's is found from its
    // replacement). `only`: that stick's and no other's.
    struct AnalysisFrom
    {
        std::string stick;
        std::optional<std::string> only;
    };
    // Of one stick file's records, the newest for `audioBytes` comes before
    // a newer one for another size, which no restore would take.
    // The newest record of `library` for the row: of the stick file
    // `stickFile` (stickFileOf(); compared by normalizedPathKey) where the
    // row has one of it. Where it has none, another copy's record only
    // where the move is certain, since the store knows only the copies it
    // kept, and a copy never backed up is no moved one:
    // - the row's records are all of one stick file, and `present` says
    //   that file is gone from the stick;
    // - else, of the newest record of each stick file, exactly one has
    //   `audioBytes` as its audio size, and its file is gone from the stick.
    // Otherwise (no `present` given included) Ambiguous: "more than one
    // copy; cannot tell which", never another copy's analysis, with one
    // exception it cannot see: where the backed-up copy is gone and a
    // byte-identical copy that was never backed up is still on the stick,
    // that copy is taken for the moved one and gets the gone file's
    // analysis (the same audio, so the same grid). A caller (the Restore
    // page, when it stages these) builds `present` from the stickFileOf()
    // keys of the stick's files.
    // With `stickFile` empty (no file in mind): the newest record where
    // they are all of one stick file, else the one copy of `audioBytes`,
    // else Ambiguous. Two files of one song are one row, and each gets its
    // own back.
    AnalysisLookup analysisFor(std::int64_t trackId, const std::string &library, const std::string &stickFile = {},
                               std::uint64_t audioBytes = 0, const StickFilePresent &present = {},
                               const AnalysisFrom &from = {});
    // The tables are a newer Seabass's (their version is above this
    // build's): left as they are, and this build neither keeps nor gives
    // back beat grids and waveforms with them (NewerAnalysisTables).
    bool analysisTablesFromNewerBuild() const
    {
        return m_analysisTablesNewer;
    }
    static constexpr const char *NewerAnalysisTables =
        "this backup's beat grids and waveforms were made by a newer Seabass, so this one leaves them as they are";
    // Every record of `library` for the row, the newest first, each Found
    // or Damaged.
    std::vector<AnalysisLookup> analysisHistory(std::int64_t trackId, const std::string &library);

    // The newest record of each row and library, as a run compares it to
    // skip what did not change (SkipAnalysisFilesUnchangedSinceLastRun).
    struct NewestAnalysis
    {
        std::string sourceStamp;
        std::optional<std::int64_t> rowTempo;
        std::uint64_t audioBytes = 0;
        // The parts it names: name ("DAT", "EXT", "2EX", "engine"), sha,
        // and the part file's size on disk.
        struct Part
        {
            std::string name;
            std::string sha;
            std::uint64_t fileBytes = 0;
        };
        std::vector<Part> parts;
        // The parts it left out (BackedUpAnalysis::partsNotKept).
        std::vector<std::string> partsNotKept;
        // BackedUpAnalysis::seabassGrid.
        std::optional<bool> seabassGrid;
    };
    struct AnalysisRecord
    {
        AnalysisLookup::Status status = AnalysisLookup::Status::None;
        std::string error;
        std::int64_t id = 0;
        std::string stick;
        std::string stickLabel;
        std::string contentSha;
        // Completed as analysisRecord() completes it.
        NewestAnalysis facts;
        // Something of it comes from a fuller record.
        bool completed = false;
    };
    AnalysisRecord analysisRecordFor(std::int64_t trackId, const std::string &library, const std::string &stickFile,
                                     std::uint64_t audioBytes, const StickFilePresent &present,
                                     const AnalysisFrom &from = {});
    // The record `id`, its parts read and checked; None where the store
    // does not hold it any more, or (with a `contentSha`) the id is another
    // record's by now. What it lacks (the .EXT and .2EX, Engine's overview
    // file) is taken from the newest record that has it of the same
    // analysis (analysis_sha), audio size, file and stick: a .DAT changed
    // by a cue edit and kept without the detailed waveforms is still the
    // one the older record's .EXT was made with.
    AnalysisLookup analysisRecord(std::int64_t id, const std::string &contentSha = {});
    // One part's bytes; nullopt with *error where it is gone or damaged.
    std::optional<std::string> analysisPart(const std::string &sha, std::string *error) const;
    // What an analysis is without the DJ's own work beside it (the cue
    // lists, PPTH, Engine's bpm, key and lock) and without what a poorer
    // copy may lack (the .EXT, the .2EX, Engine's overview file): equal for
    // two that are the same analysis.
    static std::string analysisShaOf(const BackedUpAnalysis &analysis);
    // By row, library and stick file (BackedUpAnalysis::stickFile): two
    // files of one song share a row and each is compared with its own.
    using AnalysisKey = std::tuple<std::int64_t, std::string, std::string>;
    // Of one stick (stickKeyOf()); without one, whichever stick's is newest.
    std::map<AnalysisKey, NewestAnalysis> newestAnalyses(const std::optional<std::string> &stick = std::nullopt);
    // Whose history a stick's records go into: its libraryId() (the
    // filesystem's UUID, else the label with the capacity). So a renamed
    // stick with a UUID stays the same one, a reformatted one is new, and a
    // byte-for-byte clone, which has the same UUID, shares its original's.
    // Two sticks without a UUID, of one name and one size, are one to it,
    // and share a history. A stick with nothing to tell it by goes by the
    // folder it is mounted at, or by its drive. Never "", which is the records of before sticks were kept apart:
    // no run adds to those or cuts them.
    static std::string stickKeyOf(const std::string &libraryId, const std::filesystem::path &stickRoot);
    // The sticks that have an analysis here, the one kept from last first.
    struct AnalysisStick
    {
        std::string key;
        std::string label;
        std::string lastSeen;  // ISO 8601, UTC
    };
    std::vector<AnalysisStick> analysisSticks();
    // The cue origins records (#192) kept beside the analyses: a track's
    // block as its stick has it (cue_origins_file.hpp), with what
    // domain::withLinesKept() keeps of the one before, the newest only, by
    // the row, the stick (stickKeyOf()) and the record's own key. A record
    // gone from the stick stays here.
    using CueOriginsKey = std::pair<std::int64_t, std::string>;
    using CueOriginsBlocks = std::map<CueOriginsKey, std::string>;
    void keepCueOrigins(const std::string &stick, const CueOriginsBlocks &blocks);
    // The blocks kept from `stick`; with `others`, where it has none of a
    // key, the one kept last from any stick.
    CueOriginsBlocks cueOrigins(const std::string &stick, bool others = false);
    // Every block of a key kept from sticks other than `stick`, the newest
    // first (#269): one backup may hold a track's cues from one stick and
    // the record of another.
    using CueOriginsBlockLists = std::map<CueOriginsKey, std::vector<std::string>>;
    CueOriginsBlockLists cueOriginsOfOtherSticks(const std::string &stick);
    // The other stick files (stickFileOf()) of row `trackId` kept from
    // `stick` that can be the file `stickFile` of `audioBytes` before it got
    // that name (#269): every record of one is for that very size, and none
    // was seen at or after the first of `stickFile`. Two files of one song
    // (an MP3 and a WAV of it) are one row, so the row alone does not say
    // it. None where the size is not known (0) or no analysis was kept.
    std::set<std::string> earlierNamesOf(std::int64_t trackId, const std::string &stick, const std::string &stickFile,
                                         std::uint64_t audioBytes);
    // The keys of `stick` whose block a newer Seabass kept: never replaced.
    std::set<CueOriginsKey> newerCueOrigins(const std::string &stick);
    // Whether this is the first time `stick` is found to have records of a
    // newer Seabass: a run names them once.
    bool firstNewerCueOriginsOn(const std::string &stick);

    // A track's audio file as the analyses name it: its place under
    // `stickRoot`, "Contents/...", or its file name where it is not under it.
    static std::string stickFileOf(const std::string &filePath, const std::filesystem::path &stickRoot);
    // Whether every part `newest` names is on disk at the size it was
    // written: a record with one missing or cut short is not one to skip
    // a run over (it is read off the stick again and kept anew). Does not
    // inflate the parts: that is analysisFor()'s check.
    bool partsOnDisk(const NewestAnalysis &newest) const;

    // Takes away the part files no record names (records go with their
    // row, ON DELETE CASCADE) and leftovers of writes that never finished,
    // each only once older than `minimumAge`, so a run still writing in
    // another process keeps its own: a run touches a part it finds there
    // and will name. Each part is taken inside a write transaction that
    // checks again that no record names it and that it is still that old,
    // so a run committing in another process either names it first or
    // finds it gone at its own commit (and leaves its record out). Returns
    // how many it took away.
    int sweepAnalysisParts(std::chrono::seconds minimumAge = std::chrono::hours(1));

    // Bytes of the analyses' parts on disk, for the page that says what the
    // feature costs.
    std::uint64_t analysisBytesOnDisk() const;
    // Where the analyses' parts live, derived from the database path.
    std::filesystem::path analysisDir() const;

    // How many tracks a store already on disk holds, without creating or
    // migrating anything. 0 when there is no database yet, when it is
    // unreadable, or when it predates the tracks table.
    //
    // Constructing a MetadataStore would answer the same question and
    // have side effects while doing it: it creates the database and its
    // schema on first use, and migrates a version-1 one in place. A
    // button deciding whether to grey itself out must not do either --
    // launching Seabass and never touching this feature should leave no
    // trace of it on disk.
    static int storedTrackCountIfPresent(std::filesystem::path databasePath = defaultDatabasePath());

    static std::filesystem::path defaultDatabasePath();
    // Where cover art copies live, derived from the database path.
    std::filesystem::path artworkDir() const;

private:
    // A stored row as store() finds a track's (rowIdsFor() too): what the
    // merge rule compares.
    struct StoredRow
    {
        std::int64_t id = 0;
        std::optional<int> rating;
        std::string comment;
        std::optional<int> playCount;
        std::string artworkSha;
        std::int64_t modifiedAt = 0;
        double bpm = 0.0;
    };
    // The row `track` is, found by its keys; nullopt where none is. The
    // counts say how many tracks on the stick carry each key.
    std::optional<StoredRow> findStoredRow(const domain::Track &track, const std::string &relativePath,
                                           const std::map<std::string, int> &countByMatchKey,
                                           const std::map<std::string, int> &countByFallbackKey);
    // The row's Track::storedDates.
    std::optional<domain::StoredDates> fieldDatesFor(std::int64_t trackId);
    // As valueOriginsBySourceId(), of one row; all unknown where nothing is kept.
    domain::ValueOrigins valueOriginsFor(std::int64_t trackId);
    // The genre backed up for the row (#368), nullopt where none was.
    std::optional<std::string> storedGenreFor(std::int64_t trackId);
    // Replaces it, with its date and stick. Apart from the row's authored_at,
    // which a genre never moves.
    void keepGenre(std::int64_t trackId, const std::string &genre, std::int64_t genreAt, const std::string &from);
    // Replaces them, for the row as authored at `authoredAt`.
    void keepValueOrigins(std::int64_t trackId, const std::string &authoredAt, const domain::ValueOrigins &origins);
    // The row's whole cue list replaced by `cues`.
    void replaceCues(std::int64_t trackId, const std::vector<domain::CuePoint> &cues, const std::string &table = "cues");
    // Track::datCues with Track::datCuesFile, or none kept (#377).
    // Call after the track's cues are written: the list is keyed on them.
    void replaceDatCues(std::int64_t trackId, const std::optional<std::vector<domain::CuePoint>> &cues,
                        const std::string &analysisFile);
    void openAndMigrate();

    std::filesystem::path m_databasePath;
    sqlite3 *m_db = nullptr;
    bool m_analysisTablesNewer = false;
};

}  // namespace seabass::infrastructure::local
