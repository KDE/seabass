// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/catalog_damage.hpp"
#include "domain/track.hpp"
#include "domain/track_scope.hpp"
#include "infrastructure/database_read_copy.hpp"

namespace seabass::application
{
class BarPlan;
}

namespace seabass::gui
{

// An analysis file as it was looked at: its time and size, or missing.
struct AnalysisFileLook
{
    bool there = false;
    std::filesystem::file_time_type written;
    std::uint64_t size = 0;
};

// Caches the result of scanning a catalog (rekordbox/engine/onelibrary),
// keyed on (format, path), so the many controllers that each independently
// call ScanLibrary today (8 controllers, 26 call sites at the time this was
// written) can share one real disk read per catalog per session instead of
// re-scanning the same removable-media data on every page open.
//
// Lives in gui/, not domain/application: constructing the right
// infrastructure reader for a given format string is exactly the job every
// controller's own scan-task function already does (see e.g.
// SyncController::runAnalyzeTask), just consolidated here instead of
// duplicated per controller.
//
// tracksFor() is blocking -- call it from whatever background thread
// (QtConcurrent::run task) used to call ScanLibrary directly, same as
// before. It is safe to call concurrently from multiple threads for
// different (or the same) keys: a second caller for a key another thread
// is already scanning waits for that scan to finish rather than triggering
// a redundant one.
//
// Freshness is checked by comparing the catalog's own database file
// against what was cached (CatalogStamp: its mtime and, for the real
// cache, its size, time and header and those of its -wal and -journal)
// and, for an entry that holds cues read
// from analysis files (rekordbox and OneLibrary), the state of those
// files: a player that stores a pad writes the track's ANLZ .DAT/.EXT and
// leaves both catalog files alone. For Engine it is the audio files of the
// rows with no sample rate: the cues move once such a file can be read. A
// write elsewhere (Sync's apply(),
// Clean Up, ...) should call invalidate() explicitly right after, rather
// than relying purely on the next freshness check, so a caller never has
// to wait out a filesystem timestamp granularity window to see its own
// write.
//
// progress is only ever touched on a cache miss (a hit returns instantly,
// nothing to report) -- passed in per-call rather than held as cache
// state, so the cache itself stays agnostic to which controller's
// progress properties a given caller wants updated. Callers that don't
// care (StickStatisticsController's own scan reports no progress today
// either) can omit it and get NullProgressReporter.
class LibraryCatalogCache
{
public:
    // The file a catalog is read from: export.pdb under the PIONEER
    // folder, Database2/m.db under the Engine Library folder, or
    // OneLibrary's exportLibrary.db. Its CatalogStamp says whether the
    // catalog changed; whether it opens says whether it can be read at all.
    static std::filesystem::path catalogFile(const std::string &format, const std::string &path);

    // How much of a library a caller needs, in the order the cache reads
    // it: Tracks is the catalog file alone (about 0.1 s cold on a stick),
    // Cues adds rekordbox's ANLZ pass (8 s cold on a 1161-track stick)
    // and, for Engine, the cue times of rows the player has not analysed
    // yet at their file's own sample rate (Tracks has them at a 44.1 kHz
    // guess; see LibdjinteropEngineReader::fillCues), Full adds every
    // audio file's size (3 s). A request for a stage the
    // entry already has returns at once, whatever pass is in flight; a
    // request for a stage being read waits for that pass rather than
    // starting another; a request for a stage nobody is reading runs the
    // missing passes itself, in order, on the caller's thread. The
    // overload without a Detail is Full.
    //
    // Where a track's durationSeconds comes from, by stage: at Tracks, the
    // catalog's own length, or else the length the stick's duration cache
    // holds for that file, taken by path without looking at the file; a
    // file the cache does not know reads 0. Cues adds no lengths. Full
    // probes every file still at 0 (and caches the answer on the stick),
    // and checks each length the Tracks stage took from the cache against
    // its file, probing again the ones that changed. So only Full has
    // every length there is; a page that groups or compares by length
    // (Duplicates, Clean Up) asks for Full. Filled-in lengths are marked
    // Track::durationIsProbed and are not part of the library fingerprint.
    enum class Detail { Tracks, Cues, Full };

    // What a pass leaves for a later pass of the same entry, kept with the
    // entry and committed with its tracks: the Tracks stage takes cached
    // durations without looking at the audio files, and the Full stage,
    // which stats them anyway, checks those.
    struct StageNotes
    {
        // Files whose cached duration the Tracks stage took unverified.
        std::vector<std::string> unverifiedDurationPaths;
        // Not left by a pass but set by the cache before each one: the MP3
        // cue timing setting (MatchingPolicy::correctMp3CueTiming()) as
        // the cache took it once for the call, the one its entry is
        // stamped with (readSettingsOf()). An Engine pass reads under it
        // (LibdjinteropEngineReader::setCorrectMp3CueTiming()), so a
        // Preferences change during the pass never yields rows read under
        // one setting in an entry stamped with the other.
        bool correctMp3CueTiming = true;
        // What the Tracks stage had to leave out of a damaged catalog
        // (#508): carried with the entry to every later stage.
        domain::CatalogDamage damage;
        // Why every track of an Engine library is in no playlist
        // (LibdjinteropEngineReader::playlistsUnread()), empty when the
        // playlists were read.
        std::string enginePlaylistsUnread;
        // The Engine rows have covers looked up in rekordbox's lists on the
        // stick, so they are as old as those too (CatalogStamp::covers).
        bool coversFromRekordbox = false;
    };

    // One pass of a staged read. For Detail::Tracks, `tracks` arrives
    // empty and the pass fills it from the catalog; for Cues and Full it
    // arrives holding the previous stage's result and the pass adds to
    // it in place. `notes` arrives as the previous pass left it. A pass
    // that throws leaves the cache as it was: it works on copies, so a
    // reader unwinding halfway (a pulled stick, a cancel) never leaves a
    // half-filled stage behind. A pass checks `cancel` at least once per
    // file it touches.
    using StageFn = std::function<void(Detail stage, const std::string &format, const std::string &path,
                                       std::vector<domain::Track> &tracks, StageNotes &notes,
                                       application::ProgressReporter &progress,
                                       application::CancellationToken cancel)>;
    // The one-shot shape the cache had before it had stages, kept for the
    // tests that only care about hit, miss and invalidation: the scan is
    // the Tracks pass and the other two passes add nothing.
    using ScanFn = std::function<std::vector<domain::Track>(const std::string &format, const std::string &path,
                                                              application::ProgressReporter &progress,
                                                              application::CancellationToken cancel)>;
    // What a catalog file looked like when it was read, for telling
    // whether the cache still holds what it says. The real cache takes
    // the file's mtime and its StickDatabaseStamp: a commit a player left
    // in the -wal alone (pulled without ejecting, #422) changes neither
    // the database's mtime nor its header, only the -wal beside it, and
    // every reader reads it. The -wal's 32-byte header (salts,
    // checkpoint sequence) is in the stamp too. Known gap, left open: a
    // second commit within FAT's 2-second step that leaves the files'
    // sizes and headers as they were changes nothing here. That needs
    // another program committing while Seabass reads, which Seabass does
    // not guard against (it assumes it is the stick's only writer while
    // mounted); a player cannot, as a stick is not pulled, written and
    // put back within two seconds. While another program has the -wal or
    // export.pdb open (Engine DJ, rekordbox), they are stamped by their
    // whole content: its writes may not move their time until it lets go
    // (StickDatabaseStamp::ofRead(), #522). A test's fake stamps carry the
    // mtime alone.
    struct CatalogStamp
    {
        std::chrono::system_clock::time_point mtime;
        std::optional<infrastructure::StickDatabaseStamp> files;
        // For Engine, export.pdb and exportLibrary.db beside it (#644). Not
        // part of ==: only an entry whose covers came from there goes by
        // them (Entry::isOf()).
        std::vector<infrastructure::StickDatabaseStamp> covers;

        CatalogStamp() = default;
        // Implicit, so a test's MtimeFn can still answer a time alone.
        CatalogStamp(std::chrono::system_clock::time_point time) : mtime(time) {}
        CatalogStamp(std::chrono::system_clock::time_point time, infrastructure::StickDatabaseStamp stamp)
            : mtime(time), files(std::move(stamp))
        {
        }

        // A head another program held unreadable is left out, as
        // sameAsFarAsRead() says: size and time decide for that file.
        bool operator==(const CatalogStamp &other) const
        {
            return mtime == other.mtime && files.has_value() == other.files.has_value()
                && (!files || files->sameAsFarAsRead(*other.files));
        }
    };
    using MtimeFn = std::function<CatalogStamp(const std::string &format, const std::string &path)>;

    // One shared, process-wide instance -- controllers are QML-instantiated
    // (e.g. `SyncController { id: syncController }`), so there's no single
    // C++ construction point to inject a shared cache through; a singleton
    // avoids threading a pointer through every page's QML property list for
    // what is, from any one controller's point of view, a passive,
    // stateless-looking dependency.
    static LibraryCatalogCache &instance();
    // Test seam: instance() hands out `cache` instead until called again
    // with nullptr, so a page's controller can be run against a catalog
    // whose passes a test holds at a gate. Never set in the app.
    static void setInstanceForTesting(LibraryCatalogCache *cache);
    // The passes and the freshness check the real cache runs, for a test
    // cache that wraps them (slows, holds or fails a real read) rather
    // than standing in for the stick altogether.
    static StageFn realStageForTesting();
    static MtimeFn realMtimeForTesting();

    // Real behavior: constructs the matching infrastructure reader
    // ("rekordbox"/"engine"/"onelibrary") and stats that catalog's own
    // database file.
    LibraryCatalogCache();
    // Test seams: inject fakes so staging, hit/miss/invalidate and
    // concurrency behavior can be verified without real stick data or
    // real filesystem timestamps.
    LibraryCatalogCache(StageFn stageFn, MtimeFn mtimeFn);
    LibraryCatalogCache(ScanFn scanFn, MtimeFn mtimeFn);
    // Stops the prefetch worker: cancels the pass it is in and drops the
    // queue.
    ~LibraryCatalogCache();

    LibraryCatalogCache(const LibraryCatalogCache &) = delete;
    LibraryCatalogCache &operator=(const LibraryCatalogCache &) = delete;

    // cancel: also checked every 100 ms while this call waits for another
    // thread's pass (it then throws OperationCancelled), and per track by
    // the reader for the passes this call
    // runs itself (a hit returns at once). A cancelled pass throws
    // application::OperationCancelled and caches nothing for that stage:
    // the next call runs it from scratch, never serving a truncated list.
    // Other callers waiting on the same key are woken and run it for
    // themselves.
    std::vector<domain::Track> tracksFor(const std::string &format, const std::string &path,
                                          application::ProgressReporter &progress =
                                              application::NullProgressReporter::instance(),
                                          application::CancellationToken cancel =
                                              application::CancellationToken::none());

    std::vector<domain::Track> tracksFor(const std::string &format, const std::string &path, Detail detail,
                                          application::ProgressReporter &progress =
                                              application::NullProgressReporter::instance(),
                                          application::CancellationToken cancel =
                                              application::CancellationToken::none());

    // The tracks, and the stage the entry they came from had reached,
    // taken together under one lock: a Tracks request served from an
    // entry that already holds its cues says so in `stage`, and a cue pass
    // committing a moment later cannot make the answer claim cues it does
    // not carry. `stage` is never below the stage asked for.
    struct StagedTracks
    {
        std::vector<domain::Track> tracks;
        Detail stage = Detail::Tracks;
        // What the catalog's read left out (#508); only
        // stagedTracksAllowingDamage() hands back tracks with any.
        domain::CatalogDamage damage;
        // Not a damage that stops the calls below: the tracks and their cues
        // are whole. Who takes "in no playlist" for the DJ's doing asks this
        // one (#643), and drops the entry (invalidate()) where the DJ is
        // told to try again: m.db itself looks unchanged.
        std::string enginePlaylistsUnread;
    };
    StagedTracks stagedTracksFor(const std::string &format, const std::string &path, Detail detail,
                                 application::ProgressReporter &progress = application::NullProgressReporter::instance(),
                                 application::CancellationToken cancel = application::CancellationToken::none());

    // A catalog with damaged entries (#508, domain::CatalogDamage): the
    // calls above stop with domain::CatalogDamaged, since a page taking
    // the list whole would take what is missing for something the DJ
    // removed. This one hands back what did read and says what was left
    // out, for a page that shows or plans with that in mind.
    StagedTracks stagedTracksAllowingDamage(const std::string &format, const std::string &path, Detail detail,
                                            application::ProgressReporter &progress =
                                                application::NullProgressReporter::instance(),
                                            application::CancellationToken cancel =
                                                application::CancellationToken::none());

    // How much progress a tracksFor(format, path, detail) made now would
    // announce, in the units its passes tick: one per track for each
    // stage the entry does not yet hold (the catalog read, rekordbox's
    // and OneLibrary's cue pass, and the file and cover checks of Full),
    // nothing for a stage it has or that another thread is reading. From
    // countTracks(), so a caller can announce one bar for a whole scan
    // before the first read begins (#58). Nothing when the catalog cannot
    // be counted, which the caller treats as "size unknown". Throws
    // application::OperationCancelled when `cancel` is set before a count
    // it has to make. With `plan`, each stretch is also added to it, in
    // the order the passes announce them and weighed with its weights,
    // and the units are the weighed ones: the plan a page lays its bar
    // out with (application::WeightedStretches).
    std::optional<size_t> plannedUnits(const std::string &format, const std::string &path, Detail detail,
                                       application::CancellationToken cancel = application::CancellationToken::none(),
                                       application::BarPlan *plan = nullptr);
    // The catalog's row count (LibraryReader::countTracks(): a page-header
    // sum, a count(*)), for a caller sizing its own per-row stretch on the
    // same bar. Counted once per state of the catalog file and remembered:
    // a count opens the catalog, and for OneLibrary that is SQLCipher's key
    // derivation, one call no token can interrupt (about 0.1 s here,
    // 0.4 s on the CI runner). Every planner asks for the same catalogs
    // more than once, so the first ask pays and the rest are free; a
    // rescan of an unchanged stick pays nothing. Forgotten when the
    // catalog file's mtime moves and by every invalidation. `cancel` is
    // checked before a count is made (a remembered one is returned
    // regardless), so a stop waits for one count at most; it throws
    // application::OperationCancelled. A failed count is remembered like
    // any other: the same catalog file fails the same way, and a second
    // try would be a second key derivation on a database that does not
    // open.
    std::optional<size_t> countTracks(const std::string &format, const std::string &path,
                                      application::CancellationToken cancel = application::CancellationToken::none());
    // How many of the tracks the cache holds for the catalog, as it is on
    // disk now, `scope` takes in. Nothing when it holds none: it reads no
    // catalog, only the catalog file's time. For a scan scoped to a
    // playlist, planning its passes at the playlist's size before it
    // reads anything.
    std::optional<size_t> heldInScope(const std::string &format, const std::string &path,
                                      const domain::TrackScope &scope);
    // The cues of a few of a catalog's rows, read from the stick now by the
    // readers a whole read uses, for a page that lists the library and knows
    // which tracks a save wrote. `rows` are as a read up to Cues or further
    // gave them, and hold after it what such a read would give them now, but
    // for an Engine row's metadataModifiedAt (0, unknown). Nothing the cache
    // holds is used or changed. Throws when any of them cannot be read for
    // certain, a damaged cue list among them, and `rows` is then of no use.
    static void readCuesAgain(const std::string &format, const std::string &path, std::vector<domain::Track> &rows,
                              application::CancellationToken cancel);
    // Test seam: the count countTracks() makes when it has none
    // remembered, in place of the real reader's.
    using CountFn = std::function<std::optional<size_t>(const std::string &format, const std::string &path)>;
    void setCountFnForTesting(CountFn countFn);

    // Test seams for the analysis files' check, which stands for
    // analysisCheckWindow() after it is made: the clock that window is
    // measured on (steady_clock in the app), so a test steps past it
    // without sleeping and a slow machine cannot outlast it, and how many
    // checks this cache has made (each a stat per analysis file). Set the
    // clock before the cache is first used.
    using NowFn = std::function<std::chrono::steady_clock::time_point()>;
    void setNowFnForTesting(NowFn nowFn);
    static constexpr std::chrono::milliseconds analysisCheckWindow() { return std::chrono::milliseconds(2000); }
    int analysisChecksForTesting() const;

    // Reads the rest of this library in the background, up to Full, one
    // catalog at a time on one worker thread for the whole cache (the FAT
    // driver and the USB queue serialise every read anyway): the prefetch
    // for the features that need it. A foreground tracksFor() for a stage
    // the prefetch is reading waits for it; one for a later stage runs
    // after it. Asking again for a catalog already queued adds nothing.
    // Dropped, with the entries, by invalidateEveryCatalogOn(). A pass
    // that fails in the background is forgotten: the next foreground
    // request runs it and sees the error itself.
    void prefetch(const std::string &format, const std::string &path);

    // Blocks until the prefetch queue is empty and the worker is idle.
    // For tests and for anything that must know the background reads are
    // over; never needed for correctness, since tracksFor() waits for a
    // pass in flight by itself.
    void waitUntilPrefetchIdle();

    // How many tracksFor() calls are waiting right now for a pass another
    // thread is running. For tests, to prove a caller waits rather than
    // reads, without sleeping.
    int waitingCallers();
    // Whether a refresh of this catalog is claimed or running right now
    // (claimRefresh()), so a reader would wait for it. For tests, to see
    // the claim is in place at a given moment without becoming a reader.
    bool refreshClaimedForTesting(const std::string &format, const std::string &path);

    // Bumped by every invalidation of this catalog. For tests, to see
    // that an event invalidated a catalog without reading one first.
    std::uint64_t invalidationCount(const std::string &format, const std::string &path);

    // Call after writing to this catalog (Sync's apply()/applyOne(), Clean
    // Up writes, ...) so the next tracksFor() re-scans unconditionally
    // instead of trusting a possibly-stale mtime comparison.
    void invalidate(const std::string &format, const std::string &path);

    // Same as invalidate(), plus "onelibrary" at the same path when
    // format == "rekordbox" -- the shape every rekordbox-primary write
    // path that also best-effort mirrors cues into OneLibrary's
    // exportLibrary.db needs (Clean Up, Local Cue restore, Add Cue), so
    // that mirrored cache entry doesn't go stale even though it's never
    // the format actually being edited. And "rekordbox" when format ==
    // "onelibrary": a OneLibrary cue write lands in the analysis file
    // DeviceLibrary reads its cues from too (#59). A no-op mirror
    // invalidation for Engine.
    void invalidateWithOneLibraryMirror(const std::string &format, const std::string &path);

    // What the cache held for a catalog at one moment, for a later
    // refreshPlaylists() to tell whether its entry is still the one it was
    // then and still matched the catalog file then. `held` is false when
    // the entry did not match the file (or there was none, or a pass or a
    // refresh was running for it).
    struct HeldStamp
    {
        bool held = false;
        CatalogStamp mtime;
        std::uint64_t generation = 0;
        std::uint64_t revision = 0;
        int readSettings = 0;
        // Set by claimRefresh(): the entry waits for the refresh.
        bool claimed = false;
    };
    // Taken by a save just before it writes anything: the catalog file's
    // time now, and the entry's.
    HeldStamp heldStamp(const std::string &format, const std::string &path);

    // Called by the save after its last write and before it lets the
    // background reads of the stick go again: marks the entry `before`
    // stamped as about to be refreshed, so a read from then on (a
    // prefetch the save kept out and that runs again as the save lets
    // go, among them) waits for the refresh rather than read the catalog
    // whole, only for the refresh to throw that read away. Checks what
    // refreshPlaylists() checks; false, and `before` left unclaimed, when
    // the entry would not be refreshed. Never invalidates: the save does
    // that, or refreshPlaylists() does when handed the stamp. A claimed
    // stamp must go to refreshPlaylists() or releaseClaim().
    bool claimRefresh(const std::string &format, const std::string &path, HeldStamp &before);
    // Lets a claimed entry be read again as it is, unrefreshed. For a save
    // that claimed and then did not refresh.
    void releaseClaim(const std::string &format, const std::string &path, const HeldStamp &claimed);

    // After a save whose every change to this catalog was a playlist edit:
    // re-reads only the playlist memberships and puts them on the tracks
    // the entry already holds, keeping their rows, cues and analysis
    // state, and dates the entry by the catalog file as it is after the
    // save. A playlist edit changes no track row, so the full re-read
    // (most of a second on a stick) would read the same rows back.
    //
    // Only for an entry that `before` (heldStamp() taken before the save
    // wrote) found matching the catalog file and that nothing has touched
    // since: an entry already stale before the save (someone else wrote
    // the stick, a coarse timestamp hid it) re-dated to the new file would
    // be served as fresh for good. Anything else is invalidate()d.
    //
    // The memberships are read on a thread of the cache's own, not the
    // caller's (the GUI thread, after a save): this returns at once. While
    // the read runs, a tracksFor() for the catalog waits for it, as for a
    // pass, so nobody gets the tracks with the old playlists; a pass is
    // not started meanwhile. The result goes in under the cache lock, in
    // one step, and only if nothing invalidated the catalog while it was
    // read: a newer save or an invalidation wins and the result is
    // dropped. A read that fails invalidates. The read holds a prefetch
    // ticket (application::PrefetchRegistry), so a save that starts
    // meanwhile waits for it to let go of the files.
    //
    // `before` may be claimed (claimRefresh()); the refresh then starts on
    // the claim, which nothing but an invalidation can have ended.
    //
    // Returns whether the refresh was started; when not, the catalog was
    // invalidated instead and `whyNot`, when given, says why. No mirror:
    // a playlist edit in one of rekordbox and OneLibrary does not touch
    // the other.
    bool refreshPlaylists(const std::string &format, const std::string &path, const HeldStamp &before,
                          std::string *whyNot = nullptr);
    // Blocks until no refresh is running. For tests; never needed for
    // correctness, since tracksFor() waits for a refresh by itself.
    void waitUntilRefreshesIdle();
    // Test seam: the memberships read in place of the real readers', by
    // the reader's track id as Track::sourceId spells it.
    using Memberships = std::unordered_map<std::string, std::vector<domain::PlaylistMembership>>;
    using MembershipsFn = std::function<Memberships(const std::string &format, const std::string &path)>;
    void setMembershipsFnForTesting(MembershipsFn membershipsFn);
    // The real readers, for a seam that wraps them.
    static MembershipsFn realMembershipsForTesting();

    // Every catalog on one stick at once, for a write that replaced files
    // wholesale rather than editing one catalog (a backup restore, a
    // stick clone, a format) and for a stick that was pulled: a
    // re-inserted stick whose cues changed elsewhere can keep its
    // catalog's mtime, and must not be served from RAM. Also drops every
    // queued prefetch for a catalog on that stick and cancels the one in
    // flight, so nothing reads a stick that is gone or half rewritten.
    // The mtime comparison alone is not enough: a filesystem's timestamp
    // granularity can be coarser than the gap between the write and the
    // next read.
    void invalidateEveryCatalogOn(const std::string &stickRoot);

    // Whether an analysis file of rekordbox's libraries on this stick is
    // another one than when its cues were read here, since the stick's
    // catalogs were dropped (invalidateEveryCatalogOn(), a pull): a player
    // stores a cue in it and may touch no database (#628). By size and time,
    // two seconds apart being the same (FAT), for the files that were
    // listed; false when none were. Nothing when `cancel` came first.
    std::optional<bool> analysisFilesChangedWhileAway(const std::string &stickRoot, const application::CancellationToken &cancel);

    // What a pass in flight has reported so far: the stretch it is in
    // (label and total), how far into it, and how many stretches it has
    // begun. Written by the pass's reporter, read by callers waiting for
    // the pass.
    struct PassProgress
    {
        std::mutex mutex;
        std::string label;
        size_t total = 0;
        size_t current = 0;
        std::uint64_t stretches = 0;
    };

private:

    struct Entry
    {
        // Holds everything up to and including `stage`.
        std::vector<domain::Track> tracks;
        StageNotes notes;
        CatalogStamp mtime;
        // The files the places of the cues rest on beside the catalog: the
        // analysis files the cue pass read (each row's .DAT and .EXT), for
        // Engine the audio files of rows with no sample rate (#437),
        // and their state just before it read them. Null until the entry
        // has been through that pass.
        std::shared_ptr<const std::vector<std::string>> analysisFiles;
        std::uint64_t analysisState = 0;
        // The same file by file, for a stick that comes back.
        std::shared_ptr<const std::vector<AnalysisFileLook>> analysisLooks;
        // When that state was last taken or found unchanged.
        std::chrono::steady_clock::time_point analysisCheckedAt;
        // 0 = nothing read yet, else 1 + Detail of the last stage read.
        int stage = 0;
        // The reading settings the tracks were read under (readSettingsOf()):
        // an entry read under others is stale like one from an older
        // catalog file.
        int readSettings = 0;
        // 0 = no pass running, else 1 + Detail of the pass another
        // thread is running for this key right now. Always stage + 1.
        int passInFlight = 0;
        // That pass's progress, as its own reporter sees it, for a caller
        // that waits for it to show on its own bar (#67). Null when no
        // pass runs.
        std::shared_ptr<PassProgress> passProgress;
        // A refresh is claimed (claimRefresh()) or its read is running
        // (refreshPlaylists()) for this entry: tracksFor() waits for it as
        // for a pass. `refreshRunning` tells the second from the first.
        bool refreshing = false;
        bool refreshRunning = false;
        // Bumped by everything that changes the entry once read (a pass
        // committing, a refresh going in), so a HeldStamp can tell the
        // entry it saw from one that changed since.
        std::uint64_t revision = 0;

        // Whether it was read from the files `now` stamps.
        bool isOf(const CatalogStamp &now) const
        {
            return mtime == now
                && (!notes.coversFromRekordbox
                    || std::equal(mtime.covers.begin(), mtime.covers.end(), now.covers.begin(), now.covers.end(),
                                  [](const auto &was, const auto &is) { return was.sameAsFarAsRead(is); }));
        }
    };

    // A remembered countTracks(): valid while the catalog file keeps
    // `mtime` and nothing invalidated the key since (`generation`).
    struct RememberedCount
    {
        CatalogStamp mtime;
        std::uint64_t generation = 0;
        std::optional<size_t> rows;
    };

    struct PrefetchJob
    {
        std::string format;
        std::string path;
    };

    void stopWhenTheProcessEnds();
    // Cancels the pass in progress and drops the queue; no pass starts
    // after it. Does not wait.
    void stopPrefetching();
    static std::string keyFor(const std::string &format, const std::string &path);
    // The process-wide settings that change what a pass reads for this
    // format, as one number: for Engine, MatchingPolicy's MP3 cue timing
    // correction (#50), which decides whether an MP3 row's cues are moved
    // onto rekordbox's timeline. Preferences flips it at any time, and an
    // entry read under the other value would hand a save cues off by the
    // whole lead-in. Nothing for the other formats.
    static int readSettingsOf(const std::string &format);
    static int readSettingsOf(const std::string &format, bool correctMp3CueTiming);
    void invalidateLocked(const std::string &key);
    // Whether `entry` holds cues from analysis files that were not
    // checked within analysisCheckWindow().
    bool analysisCheckDueLocked(const Entry &entry) const;
    // One try of stagedTracksFor(). `yield` is set when a save needs the
    // stick: the passes then stop.
    StagedTracks stagedTracksOnce(const std::string &format, const std::string &path, Detail detail,
                                  application::ProgressReporter &progress, application::CancellationToken cancel,
                                  application::CancellationToken yield);
    // The files' state, counted; nothing when `cancel` was set first.
    std::optional<std::uint64_t> checkAnalysisFiles(const std::vector<std::string> &files,
                                                    const application::CancellationToken &cancel);
    void noteAnalysisChecked(const std::string &key, const std::shared_ptr<const std::vector<std::string>> &files);
    void prefetchLoop();
    // The thread body of refreshPlaylists().
    void runRefresh(std::string format, std::string path, std::uint64_t generation, std::uint64_t revision);
    // Joins the refresh threads that have finished; all of them with
    // `all`, after waiting for the rest. Called with m_mutex not held.
    void reapRefreshThreads(bool all);

    StageFn m_stageFn;
    MtimeFn m_mtimeFn;
    CountFn m_countFn;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::unordered_map<std::string, Entry> m_entries;
    std::unordered_map<std::string, RememberedCount> m_counts;
    // The analysis files of the entries dropped with their stick, by key.
    struct LeftBehind
    {
        std::shared_ptr<const std::vector<std::string>> files;
        std::shared_ptr<const std::vector<AnalysisFileLook>> looks;
        std::optional<bool> changed;  // once looked at
    };
    std::unordered_map<std::string, LeftBehind> m_leftBehind;
    NowFn m_nowFn = [] { return std::chrono::steady_clock::now(); };
    std::atomic<int> m_analysisChecks{0};
    // Per-key invalidation counter, incremented by invalidate() and never
    // erased (unlike m_entries) -- lets a pass detect an invalidate()
    // that landed while it was still running, so it doesn't write a
    // since-stale result back into the cache. See tracksFor()'s own
    // comment for the exact race this closes.
    std::unordered_map<std::string, std::uint64_t> m_generation;
    int m_waiting = 0;

    // The prefetch worker, started by the first prefetch(). Guarded by
    // m_mutex; m_prefetchCv wakes the worker and waitUntilPrefetchIdle().
    std::condition_variable m_prefetchCv;
    std::deque<PrefetchJob> m_prefetchQueue;
    std::optional<PrefetchJob> m_prefetchCurrent;
    application::CancellationToken m_prefetchCancel;
    bool m_stopping = false;
    std::thread m_prefetchThread;

    // refreshPlaylists()'s reads, one thread each; a finished one sets its
    // flag and is joined by the next refresh or the destructor. Guarded by
    // m_mutex (the list by m_refreshThreadsMutex, so no join ever runs
    // under m_mutex); m_cv is notified when m_refreshesRunning drops.
    struct RefreshThread
    {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex m_refreshThreadsMutex;
    std::vector<RefreshThread> m_refreshThreads;
    int m_refreshesRunning = 0;
    MembershipsFn m_membershipsFn;
};

}  // namespace seabass::gui
