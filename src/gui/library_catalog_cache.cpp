// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/library_catalog_cache.hpp"

#include "application/prefetch_registry.hpp"

#include "gui/running_reads.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/file_times.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <system_error>

#include "application/path_key.hpp"
#include "application/phased_progress.hpp"
#include "application/ports/library_reader.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "domain/matching_policy.hpp"
#include "infrastructure/audio/duration_fill.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

namespace seabass::gui
{

namespace
{

// Passes a pass's progress on to its own caller and keeps a copy for the
// callers waiting for that pass (LibraryCatalogCache::PassProgress, #67).
class RecordingReporter : public application::ProgressReporter
{
public:
    RecordingReporter(application::ProgressReporter &inner, LibraryCatalogCache::PassProgress &record)
        : m_inner(inner), m_record(record)
    {
    }
    void start(const std::string &label, size_t total) override
    {
        {
            std::lock_guard<std::mutex> lock(m_record.mutex);
            m_record.label = label;
            m_record.total = total;
            m_record.current = 0;
            ++m_record.stretches;
        }
        m_inner.start(label, total);
    }
    void tick(size_t current) override
    {
        {
            std::lock_guard<std::mutex> lock(m_record.mutex);
            m_record.current = current;
        }
        m_inner.tick(current);
    }
    void finish() override { m_inner.finish(); }
    void phase(const std::string &label) override { m_inner.phase(label); }
    void warn(const std::string &message) override { m_inner.warn(message); }

private:
    application::ProgressReporter &m_inner;
    LibraryCatalogCache::PassProgress &m_record;
};

namespace fs = std::filesystem;

// Throws when the catalog file is not there, like the time alone did.
LibraryCatalogCache::CatalogStamp realMtime(const std::string &format, const std::string &path)
{
    const fs::path file = LibraryCatalogCache::catalogFile(format, path);
    const auto time = infrastructure::toSystemClock(seabass::infrastructure::lastWriteTime(file));
    LibraryCatalogCache::CatalogStamp stamp{time, infrastructure::StickDatabaseStamp::ofRead(file)};
    if (format == "engine") {
        const std::string pioneer =
            pathToUtf8(pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(path)) / "PIONEER");
        for (const char *list : {"rekordbox", "onelibrary"}) {
            stamp.covers.push_back(
                infrastructure::StickDatabaseStamp::ofRead(LibraryCatalogCache::catalogFile(list, pioneer)));
        }
    }
    return stamp;
}

// The analysis files a cue pass over `tracks` reads: each row's .DAT and
// .EXT under the PIONEER root, the ones a player rewrites when the DJ
// stores a pad (XDJ-RX2, OMNIS-DUO, CDJ-3000X; see
// docs/onelibrary-format.md). For Engine, whose cues are in m.db, the audio
// files their places rest on: those of the rows with no sample rate (#433).
// One put back on the stick, or replaced, moves nothing in m.db.
std::shared_ptr<const std::vector<std::string>> analysisFilesOf(const std::string &format, const std::string &path,
                                                                const std::vector<domain::Track> &tracks)
{
    auto files = std::make_shared<std::vector<std::string>>();
    if (format == "engine") {
        for (const domain::Track &track : tracks) {
            for (const domain::CuePoint &cue : track.cues) {
                if (cue.guessedRateOf && !cue.guessedRateOf->empty()) {
                    files->push_back(*cue.guessedRateOf);
                    break;
                }
            }
        }
        return files;
    }
    if (format != "rekordbox" && format != "onelibrary") {
        return nullptr;
    }
    files->reserve(2 * tracks.size());
    const fs::path root = pathFromUtf8(path);
    for (const domain::Track &track : tracks) {
        if (track.analysisFile.empty()) {
            continue;
        }
        for (const bool ext : {false, true}) {
            files->push_back(
                pathToUtf8(root / pathFromUtf8(infrastructure::rekordbox::anlzRelativePath(track.analysisFile, ext))));
        }
    }
    // A DeviceLibrary row and a OneLibrary row can name one file; once is
    // enough.
    std::sort(files->begin(), files->end());
    files->erase(std::unique(files->begin(), files->end()), files->end());
    return files;
}

// The state of those files, as one number that moves when any of them is
// rewritten, replaced, created or removed: each file's mtime and size,
// or that it is missing, folded in order. A stat per file, no directory
// read: a file rewritten in place does not move its directory's mtime
// (checked on a fixture copy: neither a touch nor an in-place write moved
// the track folder's or the P folder's; only a replace by rename moved
// the track folder's), so the directories cannot stand in for the files.
// About 2300 stats on the 1161-track fixture: 10 ms warm, possibly
// seconds cold on a slow stick, hence the token, looked at every hundred
// files. Nothing when it was set before the end.
std::optional<std::vector<AnalysisFileLook>> lookAtAnalysisFiles(const std::vector<std::string> &files,
                                                                 const application::CancellationToken &cancel)
{
    std::vector<AnalysisFileLook> looks;
    looks.reserve(files.size());
    size_t looked = 0;
    for (const std::string &file : files) {
        if (looked++ % 100 == 0 && cancel.cancelled()) {
            return std::nullopt;
        }
        std::error_code ec;
        const auto written = seabass::infrastructure::lastWriteTime(pathFromUtf8(file), ec);
        if (ec) {
            looks.emplace_back();
            continue;
        }
        const auto size = fs::file_size(pathFromUtf8(file), ec);
        looks.push_back({true, written, ec ? 0 : static_cast<std::uint64_t>(size)});
    }
    return looks;
}

std::uint64_t analysisStateOf(const std::vector<AnalysisFileLook> &looks)
{
    std::uint64_t state = 1469598103934665603ULL;
    const auto fold = [&state](std::uint64_t value) {
        state ^= value + 0x9e3779b97f4a7c15ULL + (state << 6) + (state >> 2);
    };
    for (const AnalysisFileLook &look : looks) {
        if (!look.there) {
            fold(0);
            continue;
        }
        fold(static_cast<std::uint64_t>(look.written.time_since_epoch().count()));
        fold(look.size);
    }
    return state;
}

// Whether a file is another one after the stick was away. FAT keeps times in
// steps of two seconds, and one Seabass wrote itself may have been finer
// until the stick was unplugged, as with the databases (#628).
bool isAnotherFile(const AnalysisFileLook &was, const AnalysisFileLook &is)
{
    if (was.there != is.there || was.size != is.size) {
        return true;
    }
    const auto apart = was.written < is.written ? is.written - was.written : was.written - is.written;
    return is.there && apart > std::chrono::seconds(2);
}

std::unique_ptr<application::LibraryReader> makeReader(const std::string &format, const std::string &path)
{
    if (format == "rekordbox") {
        return std::make_unique<infrastructure::rekordbox::KaitaiRekordboxReader>(path);
    }
    if (format == "engine") {
        // The audio is resolved beside the library read (the reader's
        // default audio root). Every path here is a live stick's library
        // or a browsed backup's extracted copy; a browsed backup has no
        // audio and no live stick to resolve against, so its MP3s read no
        // lead-in and their Engine cues are shown on Engine's own
        // timeline, unshifted (#50). A caller comparing a copy with a live
        // stick reads it with that stick as the audio root instead
        // (LibdjinteropEngineReader::setAudioRoot()).
        return std::make_unique<infrastructure::engine::LibdjinteropEngineReader>(path);
    }
    if (format == "onelibrary") {
        return std::make_unique<infrastructure::onelibrary::OneLibraryReader>(path);
    }
    throw std::invalid_argument("LibraryCatalogCache: unknown format \"" + format + "\"");
}

// The filesystem identity of the stick an Engine library is on, for the
// reader's local copies of covers kept in the database. Empty for a library
// in Seabass's own tree on this computer (a browsed backup), which has no
// stick of its own, and when the system knows no identity for the stick
// (readStickHardwareInfo()'s fallback, label plus size, which clones share).
std::string volumeIdentityOf(const std::string &engineLibraryPath)
{
    // "…/Engine Library/" names the same folder as "…/Engine Library".
    fs::path library = pathFromUtf8(engineLibraryPath).lexically_normal();
    if (!library.has_filename()) {
        library = library.parent_path();
    }
    // Inside Seabass's own tree, as a whole path component: ~/Seabass2 is
    // not inside ~/Seabass.
    const fs::path inside = library.lexically_relative(infrastructure::paths::localRoot().lexically_normal());
    if (!inside.empty() && *inside.begin() != "..") {
        return {};
    }
    const std::string identity =
        infrastructure::system::readStickHardwareInfo(pathToUtf8(library.parent_path()), std::string()).stickIdentifier;
    return identity.rfind('-', 0) == 0 ? std::string() : identity;
}

// What a read of Engine's cues asks about the audio files: a row the player
// has not analysed yet has no sample rate, and a cued MP3 has a lead-in (#50).
// Both from the stick's metadata cache when it knows the file as it is now,
// probed otherwise. Outlives the reader's use of it.
class EngineCueSources
{
public:
    explicit EngineCueSources(const std::string &libraryPath)
        : m_rates(infrastructure::paths::stickRootForCatalogPath(libraryPath), m_probe)
    {
    }
    EngineCueSources(const EngineCueSources &) = delete;
    EngineCueSources &operator=(const EngineCueSources &) = delete;

    void feed(infrastructure::engine::LibdjinteropEngineReader &engine)
    {
        engine.setSampleRateSource([this](const std::string &file) -> std::optional<double> {
            if (const auto rate = m_rates.rateOf(file)) {
                return rate;
            }
            // A browsed backup's audio is no file on disk, so the probe
            // above has nothing to read: the rate comes from the file's
            // first bytes out of the backup's archive instead (#258),
            // the same way its lead-in does (leadInOfTrack).
            if (const auto rate = infrastructure::audio::sampleRateOfTrack(file)) {
                return static_cast<double>(*rate);
            }
            return std::nullopt;
        });
        engine.setLeadInSource([this](const std::string &file) { return m_rates.leadInOf(file); });
    }
    // Writes what was probed to the stick's metadata cache.
    void save() { m_rates.save(); }

private:
#ifdef SEABASS_HAVE_TAGLIB
    infrastructure::audio::TagLibMetadataProbe m_probe;
#else
    application::NullTrackMetadataProbe m_probe;
#endif
    infrastructure::local::CachedSampleRates m_rates;
};

void realStage(LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
               std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
               application::ProgressReporter &progress, application::CancellationToken cancel)
{
    switch (stage) {
    case LibraryCatalogCache::Detail::Tracks: {
        auto reader = makeReader(format, path);
        reader->setProgressReporter(progress);
        reader->setCancellationToken(cancel);
        // Engine's cues on an MP3 are moved onto rekordbox's timeline as
        // they are read (#50), here too, since pages show and write back
        // what this stage read. The lead-in the stick's metadata cache
        // holds for the path, taken unchecked like the durations below,
        // or the file's first kilobytes when it holds none; the Cues
        // stage checks it.
        application::NullTrackMetadataProbe noProbe;
        std::optional<infrastructure::local::CachedSampleRates> leadIns;
        if (auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineReader *>(reader.get())) {
            engine->setCorrectMp3CueTiming(notes.correctMp3CueTiming);
            leadIns.emplace(infrastructure::paths::stickRootForCatalogPath(path), noProbe);
            engine->setLeadInSource([&leadIns](const std::string &file) { return leadIns->leadInByPathOf(file); });
        }
        // A damaged export.pdb entry (#508): the pass reads past it and
        // the entry carries what was left out. Who takes the list whole
        // stops with it there (stagedTracksFor()).
        auto *rekordbox = dynamic_cast<infrastructure::rekordbox::KaitaiRekordboxReader *>(reader.get());
        if (rekordbox != nullptr) {
            rekordbox->setTolerateDamagedEntries(true);
        }
        tracks = reader->readTracks();
        const auto *engine = dynamic_cast<const infrastructure::engine::LibdjinteropEngineReader *>(reader.get());
        notes.enginePlaylistsUnread = engine != nullptr ? engine->playlistsUnread() : std::string();
        notes.coversFromRekordbox = engine != nullptr && engine->coversFromRekordbox();
        notes.damage = rekordbox != nullptr ? rekordbox->damage() : domain::CatalogDamage{};
        // Every GUI scan goes through here, so this is the one place the
        // lengths neither catalog recorded get filled in -- duplicate
        // detection needs them to tell a radio edit from an extended mix,
        // and the results are cached on the stick so only the first scan
        // pays for it. Doing it here rather than in each controller is
        // deliberate: the fill was once wired into the CLI alone, and the
        // GUI silently found fewer duplicates as a result.
        //
        // Here, the cached lengths only, taken by path: no stat to check
        // them (on a stick with 1200 tracks the catalog does not time,
        // that stat was 2.5 s cold of a stage meant to take a tenth of
        // that) and no probe for a file the cache does not know, which
        // keeps 0 until the Full stage. The Full stage checks the taken
        // ones and probes the rest. A filled-in length is not part of a
        // track's fingerprint, so a fingerprint reads the same at every
        // stage.
        notes.unverifiedDurationPaths =
            infrastructure::audio::fillTrackDurations(tracks, path, application::DurationFill::CachedByPathOnly,
                                                      cancel)
                .unverifiedPaths;
        return;
    }
    case LibraryCatalogCache::Detail::Cues: {
        auto reader = makeReader(format, path);
        reader->setProgressReporter(progress);
        reader->setCancellationToken(cancel);
        auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineReader *>(reader.get());
        if (engine == nullptr) {
            reader->fillCues(tracks);
            return;
        }
        engine->setCorrectMp3CueTiming(notes.correctMp3CueTiming);
        // Engine's cues came with the Tracks stage, which asks no audio
        // file its sample rate, so a row the player has not analysed yet
        // (no sample rate recorded) has them at the reader's 44.1 kHz
        // guess. The Tracks stage does open audio files for one thing:
        // each cued MP3 whose metadata cache entry holds no lead-in has
        // its first 16 KB read (MaxLeadInBytesRead: the ID3 headers and
        // LeadInWindowBytes), a seek and a small read per file over USB.
        // That is paid once per stick: this stage stores every lead-in it
        // reads (CachedSampleRates::leadInOf), and the next Tracks stage
        // takes it from the cache by path. Here the file is asked its
        // rate: only for the rows that have cues and no rate, from the
        // stick's metadata cache when it knows the file, probed once
        // otherwise and cached for the next pass. The Full stage needs no
        // source of its own: it always follows this one on the same rows.
        // And every cued MP3's lead-in (#50), checked against the file:
        // what the Tracks stage took unchecked is corrected here.
        EngineCueSources sources(path);
        sources.feed(*engine);
        try {
            engine->fillCues(tracks);
        } catch (...) {
            // What was probed before a cancel is still true.
            sources.save();
            throw;
        }
        // A read-only or full stick costs a probe next time, never the pass.
        sources.save();
        return;
    }
    case LibraryCatalogCache::Detail::Full:
        cancel.throwIfCancelled();
        // What the readers used to do inside every read and do not any
        // more: a stat per audio file for its size, and for Engine and
        // OneLibrary a stat per cover to drop the ones not on disk. The
        // same completeTracks() the CLI runs after its reads, so a page
        // and the command line agree on a catalog. Checked per file, so
        // a stick pulled mid pass (invalidateEveryCatalogOn() cancels the
        // prefetch) stops within one stat.
        {
            auto reader = makeReader(format, path);
            reader->setProgressReporter(progress);
            reader->setCancellationToken(cancel);
            if (auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineReader *>(reader.get())) {
                engine->setVolumeIdentity(volumeIdentityOf(path));
            }
            reader->fillArtwork(tracks);
        }
        application::completeTracks(tracks, cancel, progress);
        // The lengths the Tracks stage left out: every file the cache did
        // not know is probed now (and cached for the next insertion),
        // unless the Cues stage above has just asked TagLib about it.
        // Rows the Tracks stage filled already have a length and are not
        // looked at again here.
        infrastructure::audio::fillTrackDurations(tracks, path, application::DurationFill::Complete, cancel);
        // And the cached lengths it took on trust: a file that changed
        // since it was probed is probed again and its rows get the new
        // length. After the fill above, so a file that no longer gives a
        // length is probed once, here, not twice.
        infrastructure::audio::verifyTrackDurations(tracks, path, notes.unverifiedDurationPaths, cancel);
        notes.unverifiedDurationPaths.clear();
        return;
    }
}

std::optional<size_t> realCount(const std::string &format, const std::string &path)
{
    try {
        return makeReader(format, path)->countTracks();
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// What realStage() announces for one stage of one catalog of `tracks`
// rows, in ticks. Kept next to realStage() so a stage that gains or
// loses an announcement changes this line too.
//
// Each stretch counted as PhasedProgress moves the bar: n for a stretch
// of n, and 1 for one announced with no count, which every stretch is
// on a catalog with no tracks. Planned at 0, an empty library's read
// ran the bar to its end before the read was done. Each stretch by the
// label it is announced with and in the order it is, into the plan a
// page lays its bar out with (application::BarPlan).
size_t unitsOfStage(LibraryCatalogCache::Detail stage, const std::string &format, size_t tracks,
                    application::BarPlan &plan)
{
    switch (stage) {
    case LibraryCatalogCache::Detail::Tracks:
        // One per row.
        return plan.add(format == "rekordbox" ? "Scanning rekordbox tracks"
                        : format == "engine" ? "Scanning Engine tracks"
                                             : "Reading OneLibrary",
                        tracks);
    case LibraryCatalogCache::Detail::Cues:
        // rekordbox and OneLibrary: one per row, the analysis files;
        // Engine: one per row, the lead-in of each cued MP3 (#50,
        // LibdjinteropEngineReader::fillCues()).
        if (format == "rekordbox") {
            return plan.add("Reading rekordbox cues", tracks);
        }
        if (format == "onelibrary") {
            return plan.add("Reading OneLibrary cues", tracks);
        }
        return format == "engine" ? plan.add("Reading Engine cues", tracks) : 0;
    case LibraryCatalogCache::Detail::Full: {
        // completeTracks(): "Checking files" per row, and "Checking cover
        // files" per row for the two catalogs that name cover files. For
        // rekordbox that second stretch is still announced, with nothing
        // to check. The duration passes announce nothing. Planned in that
        // order, the order the plan hands them out in.
        const size_t files = plan.add("Checking files", tracks);
        return files + plan.add("Checking cover files", format == "rekordbox" ? 0 : tracks);
    }
    }
    return 0;
}

int stageNumber(LibraryCatalogCache::Detail detail)
{
    return static_cast<int>(detail) + 1;
}

LibraryCatalogCache::Detail detailOf(int stageNumber)
{
    return static_cast<LibraryCatalogCache::Detail>(stageNumber - 1);
}

}  // namespace

namespace
{
std::atomic<LibraryCatalogCache *> s_instanceForTesting{nullptr};
}

int LibraryCatalogCache::readSettingsOf(const std::string &format)
{
    return readSettingsOf(format, domain::MatchingPolicy::correctMp3CueTiming());
}

void LibraryCatalogCache::readCuesAgain(const std::string &format, const std::string &path,
                                        std::vector<domain::Track> &rows, application::CancellationToken cancel)
{
    // As every pass: where an open file cannot be replaced, a save waits.
    const auto hold = application::PrefetchRegistry::instance().beginRead(path, application::CancellationToken(), cancel,
                                                                          infrastructure::mayWaitOnThisThread());
    const auto refuse = [](const domain::Track &row, const char *why) {
        throw std::runtime_error("the cues of track " + row.sourceId + " were not read again: " + why);
    };
    auto reader = makeReader(format, path);
    reader->setCancellationToken(cancel);
    if (auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineReader *>(reader.get())) {
        engine->setCorrectMp3CueTiming(domain::MatchingPolicy::correctMp3CueTiming());
        EngineCueSources sources(path);
        sources.feed(*engine);
        for (domain::Track &row : rows) {
            cancel.throwIfCancelled();
            std::optional<domain::Track> now = engine->readTrack(row.sourceId);
            if (!now || !application::samePath(now->filePath, row.filePath)) {
                refuse(row, "its row is gone or another track's");
            }
            if (now->cuesDamaged) {
                refuse(row, "they are damaged");
            }
            row.cues = std::move(now->cues);
            row.cuesDamaged = false;
            row.cueRateUnverified = now->cueRateUnverified;
            row.engineCuesOnRekordboxTimeline = now->engineCuesOnRekordboxTimeline;
            row.engineCueWriteShiftMs = now->engineCueWriteShiftMs;
            row.cueTimelineShiftMs = now->cueTimelineShiftMs;
            // The row's new edit time is not read here: unknown, not the old one.
            row.metadataModifiedAt = 0;
        }
        return;
    }
    // The pass only sets what it finds, on rows that have no cues yet.
    std::vector<bool> hadNoFile;
    for (domain::Track &row : rows) {
        // Its analysis path did not read (#508): the pass finds no file to
        // read for it, and it would come back as a track without cues.
        if (row.cuesDamaged && row.analysisFile.empty()) {
            refuse(row, "where they are did not read");
        }
        hadNoFile.push_back(row.cueFileMissing);
        row.cues.clear();
        row.cueLists = domain::Track::CueListsCheck::NotChecked;
        row.cuesDamaged = false;
        row.cueFileMissing = false;
        row.datCues.reset();
        row.datCuesFile.clear();
        row.metadataModifiedAt = 0;
    }
    reader->fillCues(rows);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const domain::Track &row = rows[i];
        if (row.cuesDamaged) {
            refuse(row, "they are damaged");
        }
        // Never analysed is a track without cues. A file that was there a
        // moment ago is a stick going.
        if (row.cueFileMissing && !hadNoFile[i]) {
            refuse(row, "its analysis file is gone");
        }
        if (!row.analysisFile.empty() && !row.cueFileMissing
            && row.cueLists == domain::Track::CueListsCheck::NotChecked) {
            refuse(row, "its row is gone");
        }
    }
}

int LibraryCatalogCache::readSettingsOf(const std::string &format, bool correctMp3CueTiming)
{
    if (format == "engine") {
        return correctMp3CueTiming ? 1 : 2;
    }
    return 0;
}

LibraryCatalogCache &LibraryCatalogCache::instance()
{
    if (LibraryCatalogCache *stand = s_instanceForTesting.load()) {
        return *stand;
    }
    static LibraryCatalogCache cache;
    return cache;
}

void LibraryCatalogCache::setInstanceForTesting(LibraryCatalogCache *cache)
{
    s_instanceForTesting.store(cache);
}

// The same files SyncController::runAnalyzeTask checks for its own
// (narrower) staleness purposes.
std::filesystem::path LibraryCatalogCache::catalogFile(const std::string &format, const std::string &path)
{
    if (format == "rekordbox") {
        return pathFromUtf8(path) / "rekordbox" / "export.pdb";
    }
    if (format == "engine") {
        return pathFromUtf8(path) / "Database2" / "m.db";
    }
    if (format == "onelibrary") {
        return pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(path));
    }
    throw std::invalid_argument("LibraryCatalogCache: unknown format \"" + format + "\"");
}

LibraryCatalogCache::LibraryCatalogCache() : m_stageFn(realStage), m_mtimeFn(realMtime), m_countFn(realCount)
{
    stopWhenTheProcessEnds();
}

LibraryCatalogCache::StageFn LibraryCatalogCache::realStageForTesting()
{
    return realStage;
}

LibraryCatalogCache::MtimeFn LibraryCatalogCache::realMtimeForTesting()
{
    return realMtime;
}

LibraryCatalogCache::LibraryCatalogCache(StageFn stageFn, MtimeFn mtimeFn)
    : m_stageFn(std::move(stageFn)), m_mtimeFn(std::move(mtimeFn)), m_countFn(realCount)
{
    stopWhenTheProcessEnds();
}

LibraryCatalogCache::LibraryCatalogCache(ScanFn scanFn, MtimeFn mtimeFn)
    : m_stageFn([scan = std::move(scanFn)](Detail stage, const std::string &format, const std::string &path,
                                           std::vector<domain::Track> &tracks, StageNotes &,
                                           application::ProgressReporter &progress,
                                           application::CancellationToken cancel) {
          if (stage == Detail::Tracks) {
              tracks = scan(format, path, progress, std::move(cancel));
          }
      }),
      m_mtimeFn(std::move(mtimeFn)), m_countFn(realCount)
{
    stopWhenTheProcessEnds();
}

bool LibraryCatalogCache::analysisCheckDueLocked(const Entry &entry) const
{
    return entry.analysisFiles && !entry.analysisFiles->empty()
        && m_nowFn() - entry.analysisCheckedAt >= analysisCheckWindow();
}

std::optional<std::uint64_t> LibraryCatalogCache::checkAnalysisFiles(const std::vector<std::string> &files,
                                                                    const application::CancellationToken &cancel)
{
    ++m_analysisChecks;
    const auto looks = lookAtAnalysisFiles(files, cancel);
    return looks ? std::optional(analysisStateOf(*looks)) : std::nullopt;
}

void LibraryCatalogCache::noteAnalysisChecked(const std::string &key,
                                              const std::shared_ptr<const std::vector<std::string>> &files)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(key);
    // Only the entry whose files were checked: one read since has its own.
    if (it != m_entries.end() && it->second.analysisFiles == files) {
        it->second.analysisCheckedAt = m_nowFn();
    }
}

void LibraryCatalogCache::setNowFnForTesting(NowFn nowFn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_nowFn = std::move(nowFn);
}

int LibraryCatalogCache::analysisChecksForTesting() const
{
    return m_analysisChecks.load();
}

void LibraryCatalogCache::setCountFnForTesting(CountFn countFn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_countFn = std::move(countFn);
    m_counts.clear();
}

std::optional<size_t> LibraryCatalogCache::heldInScope(const std::string &format, const std::string &path,
                                                       const domain::TrackScope &scope)
{
    CatalogStamp currentMtime;
    try {
        currentMtime = m_mtimeFn(format, path);
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const int readSettings = readSettingsOf(format);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(keyFor(format, path));
    // Not while a refresh puts new playlists on the tracks: the count is
    // by playlist, and the old ones are on their way out.
    if (it == m_entries.end() || it->second.stage == 0 || it->second.refreshing || !it->second.isOf(currentMtime)
        || it->second.readSettings != readSettings) {
        return std::nullopt;
    }
    return static_cast<size_t>(std::count_if(it->second.tracks.begin(), it->second.tracks.end(),
                                             [&](const domain::Track &track) { return scope.matches(track); }));
}

std::optional<size_t> LibraryCatalogCache::countTracks(const std::string &format, const std::string &path,
                                                       application::CancellationToken cancel)
{
    const std::string key = keyFor(format, path);
    std::optional<CatalogStamp> mtime;
    try {
        mtime = m_mtimeFn(format, path);
    } catch (const std::exception &) {
        // No catalog file to date the count by: count, remember nothing.
    }
    CountFn count;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        generation = m_generation[key];
        const auto found = m_counts.find(key);
        if (mtime && found != m_counts.end() && found->second.mtime == *mtime
            && found->second.generation == generation) {
            return found->second.rows;
        }
        count = m_countFn;
    }
    cancel.throwIfCancelled();
    auto hold = application::PrefetchRegistry::instance().beginRead(path, application::CancellationToken(), cancel,
                                                                    infrastructure::mayWaitOnThisThread());
    const std::optional<size_t> rows = count(format, path);
    hold.release();
    if (mtime) {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Not when an invalidation landed during the count: it may have
        // counted the catalog from before the write.
        if (m_generation[key] == generation) {
            m_counts[key] = RememberedCount{*mtime, generation, rows};
        }
    }
    return rows;
}

std::optional<size_t> LibraryCatalogCache::plannedUnits(const std::string &format, const std::string &path,
                                                        Detail detail, application::CancellationToken cancel,
                                                        application::BarPlan *plan)
{
    const int wanted = stageNumber(detail);
    const std::string key = keyFor(format, path);
    CatalogStamp currentMtime;
    try {
        currentMtime = m_mtimeFn(format, path);
    } catch (const std::exception &) {
        return std::nullopt;
    }
    int have = 0;
    std::shared_ptr<const std::vector<std::string>> analysisFiles;
    std::uint64_t analysisState = 0;
    const int readSettings = readSettingsOf(format);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_entries.find(key);
        // An entry a refresh is bringing up to the catalog file the save
        // left is planned as held: tracksFor() waits for the refresh and
        // is served from it, though its time is still the file's before.
        // Its read settings still have to be today's: tracksFor() reads
        // it all again when they are not, refresh or no refresh. A refresh
        // that fails ends in an invalidation, and the pass that follows is
        // one the plan did not count; the bar then runs on past it, as for
        // a catalog file that changes between plan and read.
        if (it != m_entries.end() && it->second.readSettings == readSettings
            && (it->second.refreshing || it->second.isOf(currentMtime))) {
            // A pass another thread is in is planned like one still to run:
            // tracksFor() waits for it and shows its progress on the
            // caller's bar as it goes (#67), so the bar neither stalls
            // through the wait nor runs past a plan that left it out.
            have = it->second.stage;
            // A Tracks request is served without the check (see
            // stagedTracksFor()), and one made lately stands.
            if (wanted > stageNumber(Detail::Tracks) && analysisCheckDueLocked(it->second)) {
                analysisFiles = it->second.analysisFiles;
                analysisState = it->second.analysisState;
            }
        }
    }
    if (analysisFiles) {
        const auto state = checkAnalysisFiles(*analysisFiles, cancel);
        if (state && *state != analysisState) {
            // A player rewrote an analysis file: tracksFor() reads it all
            // again.
            have = 0;
        } else if (state) {
            noteAnalysisChecked(key, analysisFiles);
        }
    }
    if (have >= wanted) {
        return 0;
    }
    const std::optional<size_t> tracks = countTracks(format, path, std::move(cancel));
    if (!tracks) {
        return std::nullopt;
    }
    size_t units = 0;
    application::BarPlan unweighted;
    application::BarPlan &into = plan ? *plan : unweighted;
    for (int stage = have + 1; stage <= wanted; ++stage) {
        units += unitsOfStage(detailOf(stage), format, *tracks, into);
    }
    return units;
}

// A pass in progress when the process begins to end is cancelled there
// and then, so it ends inside endProcess()'s bound for reads instead of
// running on until the bound cuts the process off without its static
// destructors (a real stick's cue stage alone takes seconds).
void LibraryCatalogCache::stopWhenTheProcessEnds()
{
    RunningReads::instance().onShutdown(this, [this] { stopPrefetching(); });
}

void LibraryCatalogCache::stopPrefetching()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
        m_prefetchQueue.clear();
        m_prefetchCancel.cancel();
    }
    m_prefetchCv.notify_all();
}

LibraryCatalogCache::~LibraryCatalogCache()
{
    application::PrefetchRegistry::instance().forgetOwner(this);
    RunningReads::instance().removeShutdownHook(this);
    stopPrefetching();
    if (m_prefetchThread.joinable()) {
        m_prefetchThread.join();
    }
    // Waits for the refreshes without a bound, as for the prefetch thread
    // above. A refresh is one query of the memberships over the catalog
    // file, not a pass: it ends on its own in about the time a playlist
    // view takes to open (a save that begins meanwhile cancels its ticket,
    // and the result is dropped as soon as the query returns). The end of the process does not get here with one running
    // unbounded either: a refresh is a RunningReads read, and endProcess()
    // bounds those.
    reapRefreshThreads(true);
}

std::string LibraryCatalogCache::keyFor(const std::string &format, const std::string &path)
{
    // One key for every spelling of the catalog path: a page hands the
    // native form on Windows, a session's derived sibling the slash
    // form, and invalidateEveryCatalogOn() builds its own. Two keys for
    // one catalog left the stale one behind after a save.
    return format + "\n" + application::normalizedPathKey(path);
}

std::vector<domain::Track> LibraryCatalogCache::tracksFor(const std::string &format, const std::string &path,
                                                            application::ProgressReporter &progress,
                                                            application::CancellationToken cancel)
{
    return tracksFor(format, path, Detail::Full, progress, std::move(cancel));
}

std::vector<domain::Track> LibraryCatalogCache::tracksFor(const std::string &format, const std::string &path,
                                                            Detail detail, application::ProgressReporter &progress,
                                                            application::CancellationToken cancel)
{
    return stagedTracksFor(format, path, detail, progress, std::move(cancel)).tracks;
}

LibraryCatalogCache::StagedTracks LibraryCatalogCache::stagedTracksFor(const std::string &format,
                                                                       const std::string &path, Detail detail,
                                                                       application::ProgressReporter &progress,
                                                                       application::CancellationToken cancel)
{
    StagedTracks read = stagedTracksAllowingDamage(format, path, detail, progress, std::move(cancel));
    if (read.damage.any()) {
        throw domain::CatalogDamaged(read.damage);
    }
    return read;
}

LibraryCatalogCache::StagedTracks LibraryCatalogCache::stagedTracksAllowingDamage(
    const std::string &format, const std::string &path, Detail detail, application::ProgressReporter &progress,
    application::CancellationToken cancel)
{
    for (;;) {
        application::CancellationToken yield;
        try {
            return stagedTracksOnce(format, path, detail, progress,
                                    application::CancellationToken::either(cancel, yield), yield);
        } catch (const application::OperationCancelled &) {
            if (!yield.cancelled() || cancel.cancelled()) {
                throw;
            }
            // Stopped by a save on the stick (#271): read once it is over.
        }
    }
}

LibraryCatalogCache::StagedTracks LibraryCatalogCache::stagedTracksOnce(const std::string &format,
                                                                        const std::string &path, Detail detail,
                                                                        application::ProgressReporter &progress,
                                                                        application::CancellationToken cancel,
                                                                        application::CancellationToken yield)
{
    const int wanted = stageNumber(detail);
    const std::string key = keyFor(format, path);
    auto currentMtime = m_mtimeFn(format, path);
    application::PrefetchRegistry::Ticket hold;
    bool holdAsked = !application::PrefetchRegistry::readsHoldUpWrites();
    // Taken once, so every pass this call runs reads under the settings
    // the entry is stamped with: handed to each pass (StageNotes).
    const bool correctMp3CueTiming = domain::MatchingPolicy::correctMp3CueTiming();
    const int readSettings = readSettingsOf(format, correctMp3CueTiming);

    std::unique_lock<std::mutex> lock(m_mutex);

    // A stage this entry already has is served at once, whatever pass is
    // running for it: the advisor's Tracks request must not sit behind
    // the prefetch's eight-second cue pass. Anything else waits while a
    // pass for this key is in flight, whether it is the stage this caller
    // wants or an earlier one (passes run in order, so a later stage can
    // only start once that one lands), rather than starting a second read
    // of the same files.
    // The analysis files' state, checked against the entry's whenever the
    // entry holds cues read from them; taken outside the lock (a stat per
    // file), so the loop takes it again if the entry changed meanwhile.
    //
    // Not for every request: at most once per entry per
    // analysisCheckWindow(), so one operation's burst of plans and reads
    // pays it once, and never for a request for Tracks alone, whose rows
    // no analysis file changes. Such a request served from an entry that
    // holds cues not checked lately is told it has Tracks only, so a
    // caller that wants cues asks for them and gets the check. A stop
    // during the check leaves the entry as it is for this call.
    std::shared_ptr<const std::vector<std::string>> checkedFiles;
    std::optional<std::uint64_t> checkedState;
    // The other thread's pass this call has shown so far, and how far.
    struct
    {
        std::shared_ptr<PassProgress> pass;
        std::uint64_t stretches = 0;
        size_t current = 0;
    } mirrored;
    for (;;) {
        Entry &entry = m_entries[key];
        // An entry a refresh is putting new playlists on is neither served
        // nor read again until it is done: waited for below, like a pass.
        bool fresh = !entry.refreshing && entry.stage > 0 && entry.isOf(currentMtime)
                     && entry.readSettings == readSettings;
        bool cuesVouchedFor = true;
        if (fresh && analysisCheckDueLocked(entry)) {
            if (checkedFiles == entry.analysisFiles) {
                // Checked in this call.
                if (checkedState && *checkedState != entry.analysisState) {
                    fresh = false;
                } else if (checkedState) {
                    entry.analysisCheckedAt = m_nowFn();
                }
            } else if (wanted <= stageNumber(Detail::Tracks)) {
                cuesVouchedFor = false;
            } else {
                const auto files = entry.analysisFiles;
                lock.unlock();
                const auto state = checkAnalysisFiles(*files, cancel);
                lock.lock();
                checkedFiles = files;
                checkedState = state;
                continue;
            }
        }
        if (fresh && entry.stage >= wanted) {
            // The stage with the tracks, under this one lock.
            return {entry.tracks,
                    cuesVouchedFor ? detailOf(entry.stage) : std::min(detailOf(entry.stage), Detail::Tracks),
                    entry.notes.damage, entry.notes.enginePlaylistsUnread};
        }
        if (entry.passInFlight == 0 && !entry.refreshing && !holdAsked) {
            // A read of the stick, so it waits for a save that writes it,
            // and before the pass is claimed: the save may ask for these
            // tracks itself, and would wait for a pass that waits for it.
            lock.unlock();
            hold = application::PrefetchRegistry::instance().beginRead(path, yield, cancel,
                                                                       infrastructure::mayWaitOnThisThread());
            holdAsked = true;
            currentMtime = m_mtimeFn(format, path);
            lock.lock();
            continue;
        }
        if (entry.passInFlight == 0 && !entry.refreshing) {
            if (!fresh) {
                // Nothing yet, or read from a catalog file that has changed
                // since: start over from the catalog.
                entry.tracks.clear();
                entry.notes = {};
                entry.stage = 0;
                entry.mtime = currentMtime;
                entry.readSettings = readSettings;
                entry.analysisFiles = nullptr;
                entry.analysisState = 0;
                entry.analysisLooks = nullptr;
                entry.analysisCheckedAt = {};
                ++entry.revision;
            }
            break;
        }
        // Woken by the pass finishing, an invalidation, or the caller's
        // own token: a page left mid-wait must not keep a worker thread
        // parked behind a cue pass that takes 8 s on a cold stick.
        ++m_waiting;
        m_cv.wait_for(lock, std::chrono::milliseconds(100));
        --m_waiting;
        // The pass being waited for, shown on this caller's bar as far as
        // it has got (#67): its stretch as it begins one, then its ticks.
        if (std::shared_ptr<PassProgress> pass = m_entries[key].passProgress) {
            std::string label;
            size_t total = 0;
            size_t current = 0;
            std::uint64_t stretches = 0;
            {
                std::lock_guard<std::mutex> passLock(pass->mutex);
                label = pass->label;
                total = pass->total;
                current = pass->current;
                stretches = pass->stretches;
            }
            if (stretches > 0) {
                lock.unlock();
                if (pass != mirrored.pass || stretches != mirrored.stretches) {
                    progress.start(label, total);
                    mirrored = {pass, stretches, 0};
                }
                if (current > mirrored.current) {
                    progress.tick(current);
                    mirrored.current = current;
                }
                lock.lock();
            }
        }
        // The files may have moved while this caller waited.
        checkedFiles = nullptr;
        if (cancel.cancelled()) {
            throw application::OperationCancelled();
        }
    }

    // The missing passes, in order, on this thread. Each works on a copy
    // and commits only once it is complete, so a reader unwinding halfway
    // leaves the previous stage in place and never a truncated one.
    //
    // The generation is captured before releasing the lock: if
    // invalidate() runs on another thread while a pass is in flight (a
    // write's own invalidate() landing while a different controller's
    // already-started read of the same catalog is still running), it bumps
    // m_generation[key] and erases the entry. A pass only commits if
    // nothing bumped it in the meantime; otherwise its result (which may
    // have read data from before whatever just invalidated it) would
    // silently overwrite the invalidation with stale data. A superseded
    // caller still finishes its own read and gets a real, if possibly
    // momentarily stale, answer; only the cache skips it.
    std::vector<domain::Track> work = m_entries[key].tracks;
    StageNotes notes = m_entries[key].notes;
    int have = m_entries[key].stage;
    const std::uint64_t generationAtStart = m_generation[key];
    bool committing = true;
    while (have < wanted) {
        const int next = have + 1;
        std::shared_ptr<PassProgress> passProgress;
        if (committing) {
            m_entries[key].passInFlight = next;
            passProgress = std::make_shared<PassProgress>();
            m_entries[key].passProgress = passProgress;
        }
        lock.unlock();

        std::shared_ptr<const std::vector<std::string>> analysisFiles;
        std::uint64_t analysisState = 0;
        std::shared_ptr<const std::vector<AnalysisFileLook>> analysisLooks;
        std::chrono::steady_clock::time_point analysisTakenAt;
        std::exception_ptr error;
        // What the pass opens is under its token too (#271). A pull takes
        // its ticket away; when the stick is back, its next read must not
        // wait for a save that may be waiting for this pass.
        const application::ReadingFor *page = application::ReadingFor::current();
        const application::ReadingFor reading(
            page != nullptr ? application::CancellationToken::either(cancel, page->cancel()) : cancel,
            page != nullptr ? page->what() : std::string());
        try {
            cancel.throwIfCancelled();
            // Before the cue pass reads them, so a file rewritten while it
            // runs leaves the entry stale rather than fresh with the old
            // cues. Inside the try: a path that does not convert must end
            // the pass like any reader error, not leave it claimed.
            if (detailOf(next) == Detail::Cues) {
                analysisFiles = analysisFilesOf(format, path, work);
                if (analysisFiles) {
                    auto looks = lookAtAnalysisFiles(*analysisFiles, cancel);
                    if (!looks) {
                        throw application::OperationCancelled();
                    }
                    analysisState = analysisStateOf(*looks);
                    analysisLooks = std::make_shared<const std::vector<AnalysisFileLook>>(std::move(*looks));
                }
                analysisTakenAt = m_nowFn();
            }
            notes.correctMp3CueTiming = correctMp3CueTiming;
            if (passProgress) {
                RecordingReporter recording(progress, *passProgress);
                m_stageFn(detailOf(next), format, path, work, notes, recording, cancel);
            } else {
                m_stageFn(detailOf(next), format, path, work, notes, progress, cancel);
            }
        } catch (...) {
            error = std::current_exception();
        }
        if (application::PrefetchRegistry::readsHoldUpWrites() && reading.cancel().cancelled()) {
            // A reader may have taken a read that was refused for a
            // database that cannot be read, or gone on without it.
            error = std::make_exception_ptr(application::OperationCancelled());
        }

        lock.lock();
        if (committing) {
            if (m_generation[key] == generationAtStart) {
                Entry &entry = m_entries[key];
                entry.passInFlight = 0;
                entry.passProgress = nullptr;
                if (!error) {
                    // Committed and the next pass claimed (at the top of
                    // the loop) under one lock, so a caller waiting for
                    // a later stage cannot slip in and read it twice.
                    entry.tracks = work;
                    entry.notes = notes;
                    entry.stage = next;
                    entry.mtime = currentMtime;
                    entry.readSettings = readSettings;
                    ++entry.revision;
                    if (detailOf(next) == Detail::Cues) {
                        entry.analysisFiles = analysisFiles;
                        entry.analysisState = analysisState;
                        entry.analysisLooks = analysisLooks;
                        entry.analysisCheckedAt = analysisTakenAt;
                    }
                }
            } else {
                // Invalidated mid pass: the entry this pass claimed is
                // gone, and one that stands in its place now belongs to
                // whoever created it. Leave it alone and finish uncached.
                committing = false;
            }
            m_cv.notify_all();
        }
        if (error) {
            lock.unlock();
            std::rethrow_exception(error);
        }
        have = next;
    }
    return {std::move(work), detailOf(have), std::move(notes.damage), std::move(notes.enginePlaylistsUnread)};
}

void LibraryCatalogCache::prefetch(const std::string &format, const std::string &path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) {
        return;
    }
    const std::string key = keyFor(format, path);
    const auto sameCatalog = [&](const PrefetchJob &job) { return keyFor(job.format, job.path) == key; };
    // The one in flight counts, unless it has been told to stop: a save
    // stopped it and asks for it again once it is over (#229), maybe
    // before the stopped pass has even returned.
    if ((m_prefetchCurrent && sameCatalog(*m_prefetchCurrent) && !m_prefetchCancel.cancelled())
        || std::any_of(m_prefetchQueue.begin(), m_prefetchQueue.end(), sameCatalog)) {
        return;
    }
    m_prefetchQueue.push_back({format, path});
    if (!m_prefetchThread.joinable()) {
        m_prefetchThread = std::thread([this] { prefetchLoop(); });
    }
    m_prefetchCv.notify_all();
}

void LibraryCatalogCache::prefetchLoop()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        m_prefetchCv.wait(lock, [this] { return m_stopping || !m_prefetchQueue.empty(); });
        if (m_stopping) {
            return;
        }
        // A pass is a read like any page's, and the end of the process has
        // to know it is running: static destructors under it (the null
        // reporter it reports to, the readers' statics) are a use after
        // destroy. Once the process is ending, no pass starts at all.
        if (!RunningReads::instance().enterUnlessEnding()) {
            m_prefetchQueue.clear();
            m_prefetchCv.notify_all();
            continue;
        }
        m_prefetchCurrent = std::move(m_prefetchQueue.front());
        m_prefetchQueue.pop_front();
        m_prefetchCancel = application::CancellationToken();
        const PrefetchJob job = *m_prefetchCurrent;
        const application::CancellationToken cancel = m_prefetchCancel;
        lock.unlock();

        // A prefetch, so it gives way to a task writing the stick (#229):
        // held while the pass may have a file open, and not taken at all
        // while such a task runs; the registry asks for it again once the
        // task is over.
        application::PrefetchRegistry::Ticket ticket = application::PrefetchRegistry::instance().begin(
            job.path, cancel, this, "catalog\n" + keyFor(job.format, job.path),
            [this, job] { prefetch(job.format, job.path); });
        ticket.workingHere();
        if (ticket.admitted()) {
            try {
                tracksFor(job.format, job.path, Detail::Full, application::NullProgressReporter::instance(), cancel);
            } catch (...) {
                // A pulled stick, a cancel, a catalog that does not parse:
                // nothing is cached for the stage that failed, and whoever
                // asks for it next reads it in the foreground and sees the
                // error for itself.
            }
        }
        ticket.release();
        RunningReads::instance().leave();

        lock.lock();
        m_prefetchCurrent.reset();
        m_prefetchCv.notify_all();
    }
}

void LibraryCatalogCache::waitUntilPrefetchIdle()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_prefetchCv.wait(lock, [this] { return m_prefetchQueue.empty() && !m_prefetchCurrent; });
}

int LibraryCatalogCache::waitingCallers()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_waiting;
}

bool LibraryCatalogCache::refreshClaimedForTesting(const std::string &format, const std::string &path)
{
    const std::string key = keyFor(format, path);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(key);
    return it != m_entries.end() && it->second.refreshing;
}

std::uint64_t LibraryCatalogCache::invalidationCount(const std::string &format, const std::string &path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_generation.find(keyFor(format, path));
    return it == m_generation.end() ? 0 : it->second;
}

void LibraryCatalogCache::invalidateLocked(const std::string &key)
{
    // Bumped (never reset) so an in-flight pass of this same key started
    // before this call can tell, once it finishes, that it's no longer
    // safe to cache its result -- see tracksFor()'s own comment.
    ++m_generation[key];
    m_entries.erase(key);
    m_counts.erase(key);
    // A caller waiting on the pass this erased would otherwise wait for a
    // result the cache is no longer going to keep.
    m_cv.notify_all();
}

void LibraryCatalogCache::invalidate(const std::string &format, const std::string &path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    invalidateLocked(keyFor(format, path));
}

void LibraryCatalogCache::invalidateEveryCatalogOn(const std::string &stickRoot)
{
    if (stickRoot.empty()) {
        return;
    }
    const fs::path root = pathFromUtf8(stickRoot);
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const std::string engine = pathToUtf8(root / "Engine Library");

    std::lock_guard<std::mutex> lock(m_mutex);
    // The background reads for this stick go first: a queued one would
    // otherwise read the stick straight back in (or fail on a pulled
    // one), and the one in flight stops at its next track.
    const auto onThisStick = [&](const PrefetchJob &job) { return application::pathIsAtOrUnder(job.path, stickRoot); };
    m_prefetchQueue.erase(std::remove_if(m_prefetchQueue.begin(), m_prefetchQueue.end(), onThisStick),
                          m_prefetchQueue.end());
    if (m_prefetchCurrent && onThisStick(*m_prefetchCurrent)) {
        m_prefetchCancel.cancel();
    }
    m_prefetchCv.notify_all();

    for (const char *format : {"rekordbox", "onelibrary"}) {
        const std::string key = keyFor(format, pioneer);
        const auto entry = m_entries.find(key);
        if (entry != m_entries.end() && entry->second.analysisFiles && entry->second.analysisLooks) {
            m_leftBehind[key] = {entry->second.analysisFiles, entry->second.analysisLooks, std::nullopt};
        } else {
            m_leftBehind.erase(key);
        }
        invalidateLocked(key);
    }
    invalidateLocked(keyFor("engine", engine));
}

std::optional<bool> LibraryCatalogCache::analysisFilesChangedWhileAway(const std::string &stickRoot,
                                                                       const application::CancellationToken &cancel)
{
    const std::string pioneer = pathToUtf8(pathFromUtf8(stickRoot) / "PIONEER");
    for (const char *format : {"rekordbox", "onelibrary"}) {
        const std::string key = keyFor(format, pioneer);
        LeftBehind left;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_leftBehind.find(key);
            if (found == m_leftBehind.end()) {
                continue;
            }
            left = found->second;
        }
        if (!left.changed) {
            ++m_analysisChecks;
            const auto looks = lookAtAnalysisFiles(*left.files, cancel);
            if (!looks || cancel.cancelled()) {
                return std::nullopt;
            }
            left.changed = !std::equal(looks->begin(), looks->end(), left.looks->begin(), left.looks->end(),
                                       [](const AnalysisFileLook &is, const AnalysisFileLook &was) { return !isAnotherFile(was, is); });
            std::lock_guard<std::mutex> lock(m_mutex);
            // Not of a later pull.
            const auto found = m_leftBehind.find(key);
            if (found != m_leftBehind.end() && found->second.files == left.files) {
                found->second.changed = left.changed;
            }
        }
        if (*left.changed) {
            return true;
        }
    }
    return false;
}

void LibraryCatalogCache::invalidateWithOneLibraryMirror(const std::string &format, const std::string &path)
{
    invalidate(format, path);
    // Both ways: the two share their cues' analysis files (#59), so a
    // OneLibrary cue write changes what DeviceLibrary reads as well.
    if (format == "rekordbox") {
        invalidate("onelibrary", path);
    } else if (format == "onelibrary") {
        invalidate("rekordbox", path);
    }
}

namespace
{

// Memberships keyed as Track::sourceId spells the reader's track id.
template <typename Id>
std::unordered_map<std::string, std::vector<domain::PlaylistMembership>> bySourceId(
    std::unordered_map<Id, std::vector<domain::PlaylistMembership>> memberships)
{
    std::unordered_map<std::string, std::vector<domain::PlaylistMembership>> keyed;
    keyed.reserve(memberships.size());
    for (auto &[id, playlists] : memberships) {
        keyed.emplace(std::to_string(id), std::move(playlists));
    }
    return keyed;
}

std::unordered_map<std::string, std::vector<domain::PlaylistMembership>> playlistMembershipsOf(
    const std::string &format, const std::string &path)
{
    if (format == "rekordbox") {
        return bySourceId(infrastructure::rekordbox::rekordboxPlaylistMemberships(path));
    }
    if (format == "onelibrary") {
        return bySourceId(infrastructure::onelibrary::oneLibraryPlaylistMemberships(path));
    }
    if (format == "engine") {
        return bySourceId(infrastructure::engine::enginePlaylistMemberships(path));
    }
    throw std::runtime_error("no playlist memberships for catalog format " + format);
}

}  // namespace

LibraryCatalogCache::HeldStamp LibraryCatalogCache::heldStamp(const std::string &format, const std::string &path)
{
    HeldStamp stamp;
    CatalogStamp fileNow;
    try {
        fileNow = m_mtimeFn(format, path);
    } catch (const std::exception &) {
        return stamp;
    }
    const int readSettings = readSettingsOf(format);
    const std::string key = keyFor(format, path);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        return stamp;
    }
    const Entry &entry = it->second;
    if (entry.stage == 0 || entry.passInFlight != 0 || entry.refreshing || !entry.isOf(fileNow)
        || entry.readSettings != readSettings) {
        return stamp;
    }
    stamp.held = true;
    stamp.mtime = entry.mtime;
    stamp.generation = m_generation[key];
    stamp.revision = entry.revision;
    stamp.readSettings = entry.readSettings;
    return stamp;
}

void LibraryCatalogCache::setMembershipsFnForTesting(MembershipsFn membershipsFn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_membershipsFn = std::move(membershipsFn);
}

LibraryCatalogCache::MembershipsFn LibraryCatalogCache::realMembershipsForTesting()
{
    return playlistMembershipsOf;
}

bool LibraryCatalogCache::refreshPlaylists(const std::string &format, const std::string &path,
                                           const HeldStamp &before, std::string *whyNot)
{
    reapRefreshThreads(false);
    const std::string key = keyFor(format, path);
    const int readSettings = readSettingsOf(format);
    // Made before ++m_refreshesRunning below: a throw between that and the
    // try would leave the count up, and waitUntilRefreshesIdle() waiting
    // for good.
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_entries.find(key);
        std::string reason;
        if (!before.held) {
            reason = "what the cache held did not match the catalog file before the save";
        } else if (it == m_entries.end() || it->second.stage == 0) {
            reason = "the cache holds nothing for it";
        } else if (m_generation[key] != before.generation) {
            reason = "it was invalidated during the save";
        } else if (it->second.passInFlight != 0) {
            // A pass started during the save or after it: it may hold rows
            // from either side of the save, and commits them over whatever
            // a refresh put in (it checks the generation, which a refresh
            // leaves alone). Read it all again rather than race it. Cannot
            // be on a claimed entry: a pass waits for the claim.
            reason = "a read of it is running";
        } else if (before.claimed ? (!it->second.refreshing || it->second.refreshRunning)
                                  : it->second.refreshing) {
            // Unclaimed, cannot be, with the stamp taken while it was not
            // refreshing and the revision checked below; kept so a second
            // refresh can never run beside the first. Claimed, the claim
            // is what holds `refreshing`, and only one refresh may run on
            // it.
            reason = before.claimed ? "its claim was lost" : "a refresh of it is running";
        } else if (it->second.revision != before.revision || it->second.mtime != before.mtime
                   || it->second.readSettings != before.readSettings || readSettings != before.readSettings) {
            reason = "what the cache holds changed during the save";
        } else if (m_stopping) {
            reason = "the cache is stopping";
        }
        if (!reason.empty()) {
            invalidateLocked(key);
            if (whyNot) {
                *whyNot = reason;
            }
            return false;
        }
        it->second.refreshing = true;
        it->second.refreshRunning = true;
        generation = m_generation[key];
        revision = it->second.revision;
        ++m_refreshesRunning;
    }

    try {
        // Room for the thread first, so nothing can throw between starting
        // it and holding it: a std::thread dropped while joinable ends the
        // process. The thread itself never takes m_refreshThreadsMutex.
        std::lock_guard<std::mutex> threadsLock(m_refreshThreadsMutex);
        m_refreshThreads.reserve(m_refreshThreads.size() + 1);
        std::thread thread([this, format, path, generation, revision, done] {
            runRefresh(format, path, generation, revision);
            done->store(true);
        });
        m_refreshThreads.push_back({std::move(thread), done});
    } catch (const std::exception &e) {
        std::lock_guard<std::mutex> lock(m_mutex);
        --m_refreshesRunning;
        const auto it = m_entries.find(key);
        if (it != m_entries.end() && m_generation[key] == generation && it->second.refreshing) {
            invalidateLocked(key);
        }
        m_cv.notify_all();
        if (whyNot) {
            *whyNot = std::string("no thread to read it on: ") + e.what();
        }
        return false;
    }
    return true;
}

bool LibraryCatalogCache::claimRefresh(const std::string &format, const std::string &path, HeldStamp &before)
{
    before.claimed = false;
    if (!before.held) {
        return false;
    }
    const std::string key = keyFor(format, path);
    const int readSettings = readSettingsOf(format);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(key);
    if (m_stopping || it == m_entries.end() || it->second.stage == 0 || m_generation[key] != before.generation
        || it->second.passInFlight != 0 || it->second.refreshing || it->second.revision != before.revision
        || it->second.mtime != before.mtime || it->second.readSettings != before.readSettings
        || readSettings != before.readSettings) {
        return false;
    }
    it->second.refreshing = true;
    it->second.refreshRunning = false;
    before.claimed = true;
    return true;
}

void LibraryCatalogCache::releaseClaim(const std::string &format, const std::string &path, const HeldStamp &claimed)
{
    if (!claimed.claimed) {
        return;
    }
    const std::string key = keyFor(format, path);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(key);
    if (it != m_entries.end() && m_generation[key] == claimed.generation && it->second.refreshing
        && !it->second.refreshRunning) {
        it->second.refreshing = false;
        m_cv.notify_all();
    }
}

void LibraryCatalogCache::runRefresh(std::string format, std::string path, std::uint64_t generation,
                                     std::uint64_t revision)
{
    const std::string key = keyFor(format, path);
    MembershipsFn membershipsFn;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        membershipsFn = m_membershipsFn;
    }
    CatalogStamp mtime;
    Memberships memberships;
    std::string failure;
    // A read like a pass's: the end of the process has to know it runs,
    // and it gives way to a save of the stick (#229).
    if (!RunningReads::instance().enterUnlessEnding()) {
        failure = "the process is ending";
    } else {
        application::CancellationToken cancel;
        application::PrefetchRegistry::Ticket ticket = application::PrefetchRegistry::instance().begin(
            path, cancel, this, "playlists\n" + key, [] {});
        // The memberships read takes a hold of its own (stickReadHold()):
        // without this it would wait for a save that waits for this ticket.
        ticket.workingHere();
        if (!ticket.admitted()) {
            failure = "a save of the stick began first";
        } else {
            // The date first, as a pass takes it: a write landing while the
            // memberships are read leaves the entry stale rather than fresh
            // with the old ones.
            try {
                mtime = m_mtimeFn(format, path);
                memberships = membershipsFn ? membershipsFn(format, path) : playlistMembershipsOf(format, path);
            } catch (const std::exception &e) {
                failure = std::string("the memberships could not be read: ") + e.what();
            } catch (...) {
                failure = "the memberships could not be read";
            }
            // The token is set by a save that began while they were read;
            // the readers do not check it, so it is checked here.
            if (failure.empty() && cancel.cancelled()) {
                failure = "a save of the stick began while they were read";
            }
        }
        ticket.release();
        RunningReads::instance().leave();
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    --m_refreshesRunning;
    const auto it = m_entries.find(key);
    // Ours still: no invalidation erased it, so no newer save, no stick
    // pulled. Anything else won, and this result is dropped.
    const bool ours = it != m_entries.end() && m_generation[key] == generation && it->second.refreshing
                      && it->second.revision == revision;
    if (ours && failure.empty()) {
        Entry &entry = it->second;
        for (domain::Track &track : entry.tracks) {
            const auto found = memberships.find(track.sourceId);
            if (found == memberships.end()) {
                track.playlists.clear();
            } else {
                track.playlists = found->second;
            }
        }
        entry.notes.enginePlaylistsUnread.clear();
        entry.mtime = mtime;
        entry.refreshing = false;
        entry.refreshRunning = false;
        ++entry.revision;
        // The row count is the same: date it by the new file too.
        const auto count = m_counts.find(key);
        if (count != m_counts.end() && count->second.generation == generation) {
            count->second.mtime = mtime;
        }
    } else if (ours) {
        invalidateLocked(key);
    }
    m_cv.notify_all();
    lock.unlock();
    if (ours && !failure.empty()) {
        // The cache is Qt-free (tools without Qt link it), so not qCDebug.
        std::cerr << "catalog cache: the playlists of " << format << " at " << path
                  << " are read again in full: " << failure << "\n";
    }
}

void LibraryCatalogCache::waitUntilRefreshesIdle()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait(lock, [this] { return m_refreshesRunning == 0; });
}

void LibraryCatalogCache::reapRefreshThreads(bool all)
{
    if (all) {
        waitUntilRefreshesIdle();
    }
    std::vector<RefreshThread> finished;
    {
        std::lock_guard<std::mutex> threadsLock(m_refreshThreadsMutex);
        for (auto it = m_refreshThreads.begin(); it != m_refreshThreads.end();) {
            // A thread past its last touch of the cache: the flag is set
            // after it, so the join waits for its return alone.
            if (all || it->done->load()) {
                finished.push_back(std::move(*it));
                it = m_refreshThreads.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (RefreshThread &refresh : finished) {
        if (refresh.thread.joinable()) {
            refresh.thread.join();
        }
    }
}

}  // namespace seabass::gui
