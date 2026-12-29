// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <djinterop/djinterop.hpp>

#include "application/phased_progress.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "application/use_cases/open_stick_backup.hpp"
#include "domain/matching_policy.hpp"
#include "gui/library_catalog_cache.hpp"
#ifdef SEABASS_TEST_HAVE_PROBE
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include <sqlite3.h>
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "empty_library_fixture.hpp"
#include "engine_rates_fixture.hpp"
#include "hang_limit.hpp"
#include "mp3_fixture.hpp"
#include "scratch_path.hpp"
#include "wal_left_behind.hpp"

using namespace seabass::gui;
using namespace std::chrono_literals;
using seabass::application::CancellationToken;
using seabass::application::OperationCancelled;

namespace
{

std::vector<seabass::domain::Track> oneTrack(const std::string &sourceId)
{
    seabass::domain::Track t;
    t.sourceId = sourceId;
    return {t};
}

bool closeTo(double a, double b)
{
    return std::fabs(a - b) < 0.001;
}

// A minimal native FLAC file: "fLaC", one STREAMINFO metadata block (the
// last one) declaring `rate` Hz and a minute of audio, and no audio
// frames. Enough for any header read; the sample rate lives in the
// block's first packed field, the length in its last.
std::string flacBytesAt(int rate)
{
    constexpr std::uint64_t totalSamples = 2880000;  // one minute at 48 kHz
    std::string out = "fLaC";
    out.push_back(static_cast<char>(0x80));  // last block, type 0 (STREAMINFO)
    out.push_back(static_cast<char>(0));
    out.push_back(static_cast<char>(0));
    out.push_back(static_cast<char>(34));
    out.append("\x10\x00\x10\x00", 4);  // min/max block size 4096
    out.append(6, '\0');                // min/max frame size unknown
    const std::uint64_t packed = (static_cast<std::uint64_t>(rate) << 44)  // 20 bits: the rate
        | (1ULL << 41)                                                     // 3 bits: channels - 1 (stereo)
        | (15ULL << 36)                                                    // 5 bits: bits per sample - 1 (16)
        | totalSamples;                                                    // 36 bits: the length
    for (int i = 7; i >= 0; --i) {
        out.push_back(static_cast<char>((packed >> (8 * i)) & 0xff));
    }
    out.append(16, '\0');  // the MD5 of the samples
    return out;
}

// A full stick backup of `stickRoot`, stored uncompressed the way a full
// backup stores a stick's files: every file under its root-relative name,
// plus the manifest.
void writeFullBackupOf(const std::filesystem::path &archivePath, const std::filesystem::path &stickRoot)
{
    namespace fs = std::filesystem;
    namespace stick_backup = seabass::infrastructure::stick_backup;
    using stick_backup::BackupManifest;
    using stick_backup::Compression;
    using stick_backup::ManifestEntryName;
    using stick_backup::PosixArchiveFile;
    using stick_backup::Zip64Writer;

    PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    for (const auto &entry : fs::recursive_directory_iterator(stickRoot)) {
        const std::string name = seabass::pathToGenericUtf8(fs::relative(entry.path(), stickRoot));
        if (entry.is_directory()) {
            writer.addDirectory(name + "/", 1);
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        const std::string content = buffer.str();
        Zip64Writer::EntrySink sink = writer.beginFile(name, 1, Compression::Store);
        sink.write(stick_backup::zip::bytesOf(std::string_view(content)));
        sink.finish();
    }
    BackupManifest manifest;
    manifest.stickIdentifier = "uuid-rate-test";
    manifest.stickLabel = "RATESTICK";
    manifest.status = stick_backup::BackupStatus::Complete;
    manifest.createdAtUnix = 1'757'000'000;
    writer.finish(manifest.serialize(), std::string(ManifestEntryName), 1);
}


// A door a fake pass stands at until the test opens it, and a note that
// it got there: the test decides the order of events, never a sleep.
class Gate
{
public:
    void open()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_open = true;
        }
        m_cv.notify_all();
    }
    // Called by the fake pass: says it has arrived, then waits.
    void arriveAndWait()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_arrived = true;
        m_cv.notify_all();
        m_cv.wait(lock, [&] { return m_open; });
    }
    void waitUntilArrived()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait(lock, [&] { return m_arrived; });
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_open = false;
    bool m_arrived = false;
};

using Detail = LibraryCatalogCache::Detail;

// A fake staged reader: records every pass it runs, fills each stage with
// something the test can tell apart (Tracks: two tracks named after the
// path; Cues: one cue each; Full: a size), and can hold any pass of any
// path at a gate.
struct FakeReader
{
    std::mutex mutex;
    std::vector<std::pair<Detail, std::string>> passes;
    std::map<std::pair<Detail, std::string>, Gate *> gates;
    // Set to make the next Cues pass of a path half-fill its copy and
    // then throw, the way a reader does when the stick is pulled.
    std::set<std::string> cuesThrowOnce;
    // What each Full pass found in the notes the Tracks pass left.
    std::vector<std::vector<std::string>> notesSeenByFull;

    int count(Detail stage, const std::string &path)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return static_cast<int>(std::count(passes.begin(), passes.end(), std::make_pair(stage, path)));
    }
    int countPath(const std::string &path)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return static_cast<int>(std::count_if(passes.begin(), passes.end(),
                                              [&](const auto &pass) { return pass.second == path; }));
    }

    LibraryCatalogCache::StageFn stageFn()
    {
        return [this](Detail stage, const std::string &, const std::string &path,
                      std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                      seabass::application::ProgressReporter &, CancellationToken cancel) {
            Gate *gate = nullptr;
            bool throwNow = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                passes.emplace_back(stage, path);
                const auto it = gates.find({stage, path});
                if (it != gates.end()) {
                    gate = it->second;
                }
                if (stage == Detail::Cues && cuesThrowOnce.erase(path) > 0) {
                    throwNow = true;
                }
            }
            if (gate) {
                gate->arriveAndWait();
            }
            switch (stage) {
            case Detail::Tracks:
                assert(tracks.empty());
                assert(notes.unverifiedDurationPaths.empty() && "a Tracks pass starts from fresh notes");
                tracks = oneTrack(path);
                tracks.push_back(oneTrack(path + "#2").front());
                notes.unverifiedDurationPaths = {path + "/taken on trust"};
                break;
            case Detail::Cues:
                assert(tracks.size() == 2 && tracks[0].cues.empty());
                for (auto &track : tracks) {
                    // Per track, then a check, like a real reader.
                    track.cues.push_back(seabass::domain::CuePoint{});
                    if (throwNow) {
                        throw std::runtime_error("stick pulled mid pass");
                    }
                    cancel.throwIfCancelled();
                }
                break;
            case Detail::Full:
                assert(tracks.size() == 2 && tracks[0].cues.size() == 1);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    notesSeenByFull.push_back(notes.unverifiedDurationPaths);
                }
                for (auto &track : tracks) {
                    track.fileSizeBytes = 42;
                }
                break;
            }
        };
    }
};

LibraryCatalogCache::MtimeFn fixedMtime()
{
    return [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
}

bool readyNow(std::future<std::vector<seabass::domain::Track>> &future)
{
    return future.wait_for(0s) == std::future_status::ready;
}

void stagedCases()
{
    const std::string stick = "/stick/PIONEER";

    // Stage 1: each Detail reads only the passes it is missing, in
    // order, and each result carries exactly its stage.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        auto tracks = cache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(tracks.size() == 2 && tracks[0].cues.empty() && tracks[0].fileSizeBytes == 0);
        auto cues = cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(cues.size() == 2 && cues[0].cues.size() == 1 && cues[0].fileSizeBytes == 0);
        auto full = cache.tracksFor("rekordbox", stick, Detail::Full);
        assert(full.size() == 2 && full[0].cues.size() == 1 && full[0].fileSizeBytes == 42);
        const std::vector<std::pair<Detail, std::string>> inOrder{
            {Detail::Tracks, stick}, {Detail::Cues, stick}, {Detail::Full, stick}};
        assert(reader.passes == inOrder);

        // An earlier stage of a Full entry is a hit and holds everything.
        auto again = cache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(again[0].fileSizeBytes == 42);
        // The overload without a Detail is Full: a hit now.
        auto plain = cache.tracksFor("rekordbox", stick);
        assert(plain[0].fileSizeBytes == 42 && reader.passes.size() == 3);

        // Cold, a Full request runs all three passes itself, in order.
        FakeReader cold;
        LibraryCatalogCache coldCache(cold.stageFn(), fixedMtime());
        auto coldFull = coldCache.tracksFor("rekordbox", stick);
        assert(coldFull[0].fileSizeBytes == 42 && cold.passes == inOrder);
        std::cout << "stage 1 (stages read in order, each only what it lacks; no Detail means Full) OK\n";
    }

    // Stage 2: a Tracks request while the Cues pass is running returns at
    // once. The Cues pass is held at a gate that only opens AFTER the
    // Tracks request has returned, so a Tracks request that waited for
    // the pass could never return at all.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        auto cuesCall = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        cuesGate.waitUntilArrived();

        const auto started = std::chrono::steady_clock::now();
        auto tracksCall = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Tracks); });
        const bool returned = tracksCall.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        const auto took = std::chrono::steady_clock::now() - started;
        const bool cuesStillHeld = !readyNow(cuesCall);
        cuesGate.open();  // before asserting, so a failure cannot hang the process
        assert(returned && "a Tracks request must not wait for the Cues pass");
        assert(cuesStillHeld);
        auto tracks = tracksCall.get();
        assert(tracks.size() == 2 && tracks[0].cues.empty());
        assert(reader.count(Detail::Tracks, stick) == 1);
        auto cues = cuesCall.get();
        assert(cues[0].cues.size() == 1 && reader.count(Detail::Cues, stick) == 1);
        std::cout << "stage 2 (Tracks during the Cues pass returns at once, took "
                  << std::chrono::duration_cast<std::chrono::microseconds>(took).count() << " us) OK\n";
    }

    // Stage 3: a Cues request during the Cues pass waits for that pass
    // and gets its result; the pass runs once. The waiter is seen
    // waiting (waitingCallers), not assumed to be.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        auto first = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        cuesGate.waitUntilArrived();
        auto second = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        while (cache.waitingCallers() != 1) {
            std::this_thread::yield();
        }
        assert(!readyNow(second) && !readyNow(first));
        cuesGate.open();
        auto a = first.get();
        auto b = second.get();
        assert(a.size() == 2 && b.size() == 2 && a[0].cues.size() == 1 && b[0].cues.size() == 1);
        assert(a[0].sourceId == b[0].sourceId);
        assert(reader.count(Detail::Tracks, stick) == 1);
        assert(reader.count(Detail::Cues, stick) == 1 && "the waiter must not read the cues a second time");
        assert(reader.count(Detail::Full, stick) == 0);
        std::cout << "stage 3 (Cues during the Cues pass waits, one read) OK\n";
    }

    // Stage 4: a Full request during the Cues pass waits for it, then the
    // Full pass runs once, after it.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        auto cuesCall = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        cuesGate.waitUntilArrived();
        auto fullCall = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Full); });
        while (cache.waitingCallers() != 1) {
            std::this_thread::yield();
        }
        assert(reader.count(Detail::Full, stick) == 0);
        cuesGate.open();
        auto full = fullCall.get();
        cuesCall.get();
        assert(full[0].fileSizeBytes == 42);
        const std::vector<std::pair<Detail, std::string>> inOrder{
            {Detail::Tracks, stick}, {Detail::Cues, stick}, {Detail::Full, stick}};
        assert(reader.passes == inOrder);
        std::cout << "stage 4 (Full during the Cues pass runs after it, each pass once) OK\n";
    }

    // Stage 5: prefetch reads to Full in the background; a Full request
    // afterwards reads nothing, and prefetching it again reads nothing.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.prefetch("rekordbox", stick);
        cache.waitUntilPrefetchIdle();
        const std::vector<std::pair<Detail, std::string>> inOrder{
            {Detail::Tracks, stick}, {Detail::Cues, stick}, {Detail::Full, stick}};
        assert(reader.passes == inOrder);
        auto full = cache.tracksFor("rekordbox", stick);
        assert(full[0].fileSizeBytes == 42 && reader.passes.size() == 3);
        cache.prefetch("rekordbox", stick);
        cache.waitUntilPrefetchIdle();
        assert(reader.passes.size() == 3);
        std::cout << "stage 5 (prefetch reaches Full, a later Full request reads nothing) OK\n";
    }

    // Stage 6: a foreground request for the stage the prefetch is
    // reading waits for the prefetch; one for an earlier stage does not.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.prefetch("rekordbox", stick);
        cuesGate.waitUntilArrived();

        auto tracks = cache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(tracks.size() == 2 && tracks[0].cues.empty());
        auto cuesCall = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        while (cache.waitingCallers() != 1) {
            std::this_thread::yield();
        }
        assert(!readyNow(cuesCall));
        cuesGate.open();
        auto cues = cuesCall.get();
        assert(cues[0].cues.size() == 1);
        cache.waitUntilPrefetchIdle();
        assert(reader.count(Detail::Tracks, stick) == 1);
        assert(reader.count(Detail::Cues, stick) == 1 && "the foreground must not re-read what the prefetch reads");
        assert(reader.count(Detail::Full, stick) == 1);
        std::cout << "stage 6 (a foreground request waits for the prefetch's pass, one read) OK\n";
    }

    // Stage 7: invalidateEveryCatalogOn() mid prefetch drops the queued
    // work for that stick, cancels the pass in flight so it caches
    // nothing, and leaves another stick's queued work alone.
    {
        FakeReader reader;
        Gate cuesGate;
        const std::string s1Pioneer = "/s1/PIONEER";
        const std::string s1Engine = "/s1/Engine Library";
        const std::string s2Pioneer = "/s2/PIONEER";
        reader.gates[{Detail::Cues, s1Pioneer}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.prefetch("rekordbox", s1Pioneer);
        cache.prefetch("engine", s1Engine);
        cache.prefetch("rekordbox", s2Pioneer);
        cuesGate.waitUntilArrived();
        const auto before = cache.invalidationCount("rekordbox", s1Pioneer);

        cache.invalidateEveryCatalogOn("/s1");
        // The pass in flight finds its token cancelled at its next track.
        cuesGate.open();
        cache.waitUntilPrefetchIdle();

        assert(cache.invalidationCount("rekordbox", s1Pioneer) == before + 1);
        assert(cache.invalidationCount("onelibrary", s1Pioneer) >= 1);
        assert(cache.invalidationCount("engine", s1Engine) >= 1);
        assert(reader.countPath(s1Engine) == 0 && "queued work for the invalidated stick must be dropped");
        assert(reader.count(Detail::Full, s1Pioneer) == 0 && "a cancelled prefetch must not go on");
        assert(reader.count(Detail::Full, s2Pioneer) == 1 && "another stick's queue must be untouched");
        // Nothing of s1 is cached: not the cancelled Cues pass, and not
        // the Tracks stage read before the invalidation either.
        const int tracksBefore = reader.count(Detail::Tracks, s1Pioneer);
        auto again = cache.tracksFor("rekordbox", s1Pioneer, Detail::Cues);
        assert(again[0].cues.size() == 1);
        assert(reader.count(Detail::Tracks, s1Pioneer) == tracksBefore + 1);
        // s2 was prefetched to Full and still is.
        const auto s2Passes = reader.countPath(s2Pioneer);
        cache.tracksFor("rekordbox", s2Pioneer);
        assert(reader.countPath(s2Pioneer) == s2Passes);
        std::cout << "stage 7 (invalidation mid prefetch drops the stick's queue and its pass) OK\n";
    }

    // Stage 8: a pass that throws halfway (the stick pulled) leaves the
    // previous stage exactly as it was: never a truncated one. In the
    // background the worker survives it and goes on to the next catalog.
    {
        FakeReader reader;
        reader.cuesThrowOnce.insert(stick);
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        bool threw = false;
        try {
            cache.tracksFor("rekordbox", stick, Detail::Cues);
        } catch (const std::runtime_error &) {
            threw = true;
        }
        assert(threw);
        auto tracks = cache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(tracks.size() == 2 && tracks[0].cues.empty() && "the half-filled Cues copy must not leak in");
        assert(reader.count(Detail::Tracks, stick) == 1);
        auto cues = cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(cues[0].cues.size() == 1 && cues[1].cues.size() == 1);
        assert(reader.count(Detail::Cues, stick) == 2);

        FakeReader background;
        const std::string other = "/other/PIONEER";
        background.cuesThrowOnce.insert(stick);
        LibraryCatalogCache bgCache(background.stageFn(), fixedMtime());
        bgCache.prefetch("rekordbox", stick);
        bgCache.prefetch("rekordbox", other);
        bgCache.waitUntilPrefetchIdle();
        assert(background.count(Detail::Full, stick) == 0);
        assert(background.count(Detail::Full, other) == 1);
        auto bgTracks = bgCache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(bgTracks[0].cues.empty() && background.count(Detail::Tracks, stick) == 1);
        std::cout << "stage 8 (a pass that throws caches nothing for its stage) OK\n";
    }

    // Stage 9: a catalog file that changed since the read starts over at
    // Tracks, whatever stage the entry had reached.
    {
        FakeReader reader;
        std::atomic<int> seconds{0};
        auto mtimeFn = [&](const std::string &, const std::string &) {
            return std::chrono::system_clock::time_point{} + std::chrono::seconds(seconds.load());
        };
        LibraryCatalogCache cache(reader.stageFn(), mtimeFn);
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        seconds = 1;
        cache.tracksFor("rekordbox", stick, Detail::Tracks);
        assert(reader.count(Detail::Tracks, stick) == 2);
        assert(reader.count(Detail::Cues, stick) == 1);
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(reader.count(Detail::Cues, stick) == 2);
        std::cout << "stage 9 (a changed catalog file starts over at Tracks) OK\n";
    }

    // Stage 10: an invalidation while a waiter sits behind a pass frees
    // the waiter to read for itself, and the superseded pass commits
    // nothing.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        auto first = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        cuesGate.waitUntilArrived();
        {
            std::lock_guard<std::mutex> lock(reader.mutex);
            reader.gates.clear();  // the waiter's own read must not stop at the gate
        }
        auto second = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        while (cache.waitingCallers() != 1 && !readyNow(second)) {
            std::this_thread::yield();
        }
        cache.invalidate("rekordbox", stick);
        auto b = second.get();  // returns while the first pass is still held
        assert(b[0].cues.size() == 1);
        assert(!readyNow(first));
        cuesGate.open();
        first.get();
        const int passes = static_cast<int>(reader.passes.size());
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(static_cast<int>(reader.passes.size()) == passes && "the waiter's read is the cached one");
        std::cout << "stage 10 (an invalidation frees the waiters; the superseded pass commits nothing) OK\n";
    }

    // Stage 11: a waiter's own token ends its wait. The Cues pass is held
    // at a gate; a second Cues request is seen waiting, its token is
    // cancelled, and it must leave with OperationCancelled while the
    // gate is still shut. The pass still runs exactly once.
    {
        FakeReader reader;
        Gate cuesGate;
        reader.gates[{Detail::Cues, stick}] = &cuesGate;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());

        auto first = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Cues); });
        cuesGate.waitUntilArrived();
        CancellationToken token;
        auto waiter = std::async(std::launch::async, [&] {
            try {
                cache.tracksFor("rekordbox", stick, Detail::Cues, seabass::application::NullProgressReporter::instance(),
                                token);
                return std::string("returned");
            } catch (const seabass::application::OperationCancelled &) {
                return std::string("cancelled");
            }
        });
        while (cache.waitingCallers() == 0) {
            std::this_thread::yield();
        }
        token.cancel();
        const bool left = waiter.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        const bool cuesStillHeld = !readyNow(first);
        cuesGate.open();  // before asserting, so a failure cannot hang the process
        assert(left && "a cancelled waiter must leave while the pass is still held");
        assert(cuesStillHeld);
        assert(waiter.get() == "cancelled");
        first.get();
        assert(reader.count(Detail::Cues, stick) == 1);
        std::cout << "stage 11 (a cancelled waiter leaves the wait) OK\n";
    }

    // Stage 12: the stage comes back with the tracks, from the entry that
    // served them. An entry at Cues answering a Tracks request says Cues:
    // the fingerprint reader decides "cues known" from this, and asking
    // for the stage separately raced a cue pass committing in between.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        const auto cold = cache.stagedTracksFor("rekordbox", stick, Detail::Tracks);
        assert(cold.stage == Detail::Tracks && cold.tracks[0].cues.empty());
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        const auto served = cache.stagedTracksFor("rekordbox", stick, Detail::Tracks);
        assert(served.stage == Detail::Cues && "an entry at Cues answers a Tracks request with stage Cues");
        assert(served.tracks[0].cues.size() == 1 && "and the tracks it hands out carry those cues");
        assert(reader.count(Detail::Cues, stick) == 1);
        const auto full = cache.stagedTracksFor("rekordbox", stick, Detail::Full);
        assert(full.stage == Detail::Full && full.tracks[0].fileSizeBytes == 42);
        assert(cache.stagedTracksFor("rekordbox", stick, Detail::Tracks).stage == Detail::Full);
        std::cout << "stage 12 (the stage reached comes back with the tracks, under one lock) OK\n";
    }

    // Stage 13: what the Tracks pass notes (the durations it took from the
    // cache unverified) reaches the Full pass of the same entry, and a
    // re-read after an invalidation starts from fresh notes.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.tracksFor("rekordbox", stick, Detail::Tracks);
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        cache.tracksFor("rekordbox", stick, Detail::Full);
        assert(reader.notesSeenByFull.size() == 1);
        assert(reader.notesSeenByFull[0] == std::vector<std::string>{stick + "/taken on trust"});
        cache.invalidate("rekordbox", stick);
        cache.tracksFor("rekordbox", stick);  // the fake asserts its Tracks pass gets empty notes
        assert(reader.notesSeenByFull.size() == 2);
        std::cout << "stage 13 (the Tracks pass's notes reach the Full pass) OK\n";
    }

    // Stage 14: a stick pulled in the middle of the Full pass. The pass is
    // the real application::fillFileSizes over real files; the stick is
    // "pulled" (invalidateEveryCatalogOn) from inside the pass, right
    // after its third stat, and the files' stats are counted as they run.
    // The prefetch worker must stop within one file: no stat after that
    // one, nothing cached at Full, and the worker idle again.
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_full_cancel";
        fs::remove_all(root);
        const fs::path contents = root / "Contents";
        fs::create_directories(contents);
        constexpr int fileCount = 20;
        for (int i = 0; i < fileCount; ++i) {
            std::ofstream(contents / ("t" + std::to_string(i) + ".mp3"), std::ios::binary) << "audio";
        }
        const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");
        const std::string stickRoot = seabass::pathToUtf8(root);

        struct PullingReporter : seabass::application::ProgressReporter
        {
            std::function<void()> pull;
            std::atomic<int> statted{0};
            std::atomic<int> afterPull{0};
            bool pulled = false;
            void start(const std::string &, size_t) override {}
            void finish() override {}
            void warn(const std::string &) override {}
            void tick(size_t) override
            {
                ++statted;
                if (pulled) {
                    ++afterPull;
                } else if (statted == 3) {
                    pulled = true;
                    pull();
                }
            }
        };
        PullingReporter reporter;
        std::atomic<int> fullPasses{0};
        std::atomic<int> fullCompleted{0};
        auto stage = [&](Detail detail, const std::string &, const std::string &, std::vector<seabass::domain::Track> &tracks,
                         LibraryCatalogCache::StageNotes &, seabass::application::ProgressReporter &,
                         CancellationToken cancel) {
            if (detail == Detail::Tracks) {
                for (int i = 0; i < fileCount; ++i) {
                    seabass::domain::Track track;
                    track.sourceId = std::to_string(i);
                    track.filePath = seabass::pathToUtf8(contents / ("t" + std::to_string(i) + ".mp3"));
                    tracks.push_back(track);
                }
            } else if (detail == Detail::Full) {
                ++fullPasses;
                seabass::application::fillFileSizes(tracks, cancel, reporter);
                ++fullCompleted;
            }
        };
        LibraryCatalogCache cache(stage, fixedMtime());
        reporter.pull = [&] { cache.invalidateEveryCatalogOn(stickRoot); };
        cache.prefetch("rekordbox", pioneer);
        cache.waitUntilPrefetchIdle();

        assert(fullPasses == 1);
        assert(fullCompleted == 0 && "the Full pass must not run to its end after the stick is pulled");
        assert(reporter.statted == 3 && "no file is stat'd after the one during which the stick was pulled");
        assert(reporter.afterPull == 0);
        const int stattedBeforeStop = reporter.statted;
        // Nothing of the cancelled pass is cached: a Full request reads
        // the sizes again, all of them.
        reporter.pull = [] {};
        reporter.pulled = true;
        const auto again = cache.stagedTracksFor("rekordbox", pioneer, Detail::Full);
        assert(fullPasses == 2 && fullCompleted == 1);
        assert(again.stage == Detail::Full && again.tracks.size() == fileCount && again.tracks[19].fileSizeBytes == 5);
        std::cout << "stage 14 (a stick pulled mid Full stops the prefetch within one file: " << stattedBeforeStop
                  << " stats ran, " << fileCount << " named) OK\n";
        fs::remove_all(root);
    }

    // Stage 15 (#58): plannedUnits() is what the passes still to run
    // would announce, from the catalog's row count: a unit per row for
    // the catalog read, for every catalog's cue pass, and for Full's file
    // check (plus its cover check for the two catalogs that name cover
    // files); nothing for a stage the entry holds; unknown when the
    // catalog cannot be counted.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.setCountFnForTesting([](const std::string &format, const std::string &path) -> std::optional<size_t> {
            if (path == "/nocount/PIONEER") {
                return std::nullopt;
            }
            return format == "engine" ? 20 : 10;
        });
        assert(cache.plannedUnits("rekordbox", stick, Detail::Tracks) == 10);
        assert(cache.plannedUnits("rekordbox", stick, Detail::Cues) == 20);
        // rekordbox's cover check is announced with nothing to check: one.
        assert(cache.plannedUnits("rekordbox", stick, Detail::Full) == 10 + 10 + 10 + 1);
        // Engine's cue pass ticks a row at a time while it asks each cued
        // MP3's lead-in (#50).
        assert(cache.plannedUnits("engine", "/stick/Engine Library", Detail::Full) == 20 + 20 + 40);
        // OneLibrary's cue pass reads its analysis files (#59): a unit a row.
        assert(cache.plannedUnits("onelibrary", stick, Detail::Full) == 10 + 10 + 20);
        assert(!cache.plannedUnits("rekordbox", "/nocount/PIONEER", Detail::Full).has_value());
        assert(cache.countTracks("rekordbox", stick) == 10);

        cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(cache.plannedUnits("rekordbox", stick, Detail::Tracks) == 0 && "a stage the entry holds costs nothing");
        assert(cache.plannedUnits("rekordbox", stick, Detail::Cues) == 0);
        assert(cache.plannedUnits("rekordbox", stick, Detail::Full) == 10 + 1 && "only the file and cover checks are left");
        cache.tracksFor("rekordbox", stick, Detail::Full);
        assert(cache.plannedUnits("rekordbox", stick, Detail::Full) == 0);
        cache.invalidate("rekordbox", stick);
        assert(cache.plannedUnits("rekordbox", stick, Detail::Full) == 31 && "an invalidated entry is read again");
        std::cout << "stage 15 (plannedUnits counts the passes still to run) OK\n";
    }

    // Stage 15c: planned with weights, each stretch takes its count times
    // the weight of its label, and one with nothing to count still 1: the
    // bar a page weighs with application::WeightedStretches. A label the
    // weights do not list weighs 1.
    {
        FakeReader reader;
        LibraryCatalogCache cache(reader.stageFn(), fixedMtime());
        cache.setCountFnForTesting([](const std::string &format, const std::string &) -> std::optional<size_t> {
            return format == "engine" ? 20 : 10;
        });
        const seabass::application::StretchWeights weights{
            {"Scanning rekordbox tracks", 2}, {"Reading rekordbox cues", 30}, {"Scanning Engine tracks", 5},
            {"Reading Engine cues", 7},       {"Reading OneLibrary", 3},       {"Reading OneLibrary cues", 11},
            {"Checking files", 13},           {"Checking cover files", 17},
        };
        const auto planned = [&](const std::string &format, const std::string &path, Detail detail) {
            seabass::application::BarPlan plan(weights);
            const auto units = cache.plannedUnits(format, path, detail, CancellationToken::none(), &plan);
            assert(units == plan.total() && "the plan holds every unit planned");
            return units;
        };
        assert(planned("rekordbox", stick, Detail::Tracks) == 10 * 2);
        assert(planned("rekordbox", stick, Detail::Cues) == 10 * 2 + 10 * 30);
        // rekordbox's cover check has nothing to count: 1, not 17.
        assert(planned("rekordbox", stick, Detail::Full) == 10 * 2 + 10 * 30 + 10 * 13 + 1);
        assert(planned("engine", "/stick/Engine Library", Detail::Full) == 20 * 5 + 20 * 7 + 20 * 13 + 20 * 17);
        assert(planned("onelibrary", stick, Detail::Full) == 10 * 3 + 10 * 11 + 10 * 13 + 10 * 17);
        // Unweighted, the same plan as ever.
        assert(cache.plannedUnits("rekordbox", stick, Detail::Full) == 31);
        // Each stretch is in the plan, in the order the passes announce
        // them: the plan hands out a label's spans first planned, first.
        {
            seabass::application::BarPlan plan(weights);
            cache.plannedUnits("rekordbox", stick, Detail::Full, CancellationToken::none(), &plan);
            cache.plannedUnits("engine", "/stick/Engine Library", Detail::Full, CancellationToken::none(), &plan);
            assert(plan.take("Scanning rekordbox tracks") == 10 * 2);
            assert(plan.take("Reading rekordbox cues") == 10 * 30);
            assert(plan.take("Checking files") == 10 * 13 && "rekordbox's file check first");
            assert(plan.take("Checking cover files") == 1);
            assert(plan.take("Checking files") == 20 * 13 && "then Engine's");
            assert(plan.take("Checking cover files") == 20 * 17);
            assert(!plan.take("Checking files").has_value() && "and no more");
        }
        cache.tracksFor("rekordbox", stick, Detail::Cues);
        assert(planned("rekordbox", stick, Detail::Full) == 10 * 13 + 1 && "only the checks are left, weighed");
        std::cout << "stage 15c (a weighted plan weighs each stretch by its label) OK\n";
    }

    // Stage 15b (#67): a pass another thread is in (the prefetch, say) is
    // planned like one still to run, and a caller that waits for it sees
    // its progress on its own bar as it goes: no stall at the start, no
    // second read, and the bar ends on what was planned.
    {
        std::mutex m;
        std::condition_variable cv;
        bool halfway = false;
        bool release = false;
        std::atomic<int> reads{0};
        LibraryCatalogCache::StageFn stageFn = [&](Detail stage, const std::string &, const std::string &,
                                                   std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &,
                                                   seabass::application::ProgressReporter &progress, CancellationToken) {
            if (stage != Detail::Tracks) {
                return;
            }
            ++reads;
            progress.start("Scanning rekordbox tracks", 10);
            for (size_t i = 1; i <= 5; ++i) {
                progress.tick(i);
            }
            {
                std::unique_lock<std::mutex> lock(m);
                halfway = true;
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
            for (size_t i = 6; i <= 10; ++i) {
                progress.tick(i);
            }
            tracks.assign(10, seabass::domain::Track{});
        };
        LibraryCatalogCache cache(stageFn, fixedMtime());
        cache.setCountFnForTesting([](const std::string &, const std::string &) -> std::optional<size_t> { return 10; });

        auto first = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Tracks); });
        {
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [&] { return halfway; });
        }
        assert(cache.plannedUnits("rekordbox", stick, Detail::Tracks) == 10 && "a pass in flight is planned, not counted as done");

        struct Recorder : seabass::application::ProgressReporter
        {
            std::mutex m;
            std::vector<std::pair<std::string, size_t>> starts;
            std::vector<size_t> ticks;
            void start(const std::string &label, size_t total) override
            {
                std::lock_guard<std::mutex> lock(m);
                starts.emplace_back(label, total);
            }
            void tick(size_t current) override
            {
                std::lock_guard<std::mutex> lock(m);
                ticks.push_back(current);
            }
            void finish() override {}
            void warn(const std::string &) override {}
        } recorder;
        auto waiter = std::async(std::launch::async, [&] { return cache.tracksFor("rekordbox", stick, Detail::Tracks, recorder); });
        // The waiter shows the pass as far as it has got before it ends.
        seabass::tests::holdUntil("the case, until the waiter shows how far the pass is", [&] {
            const std::lock_guard<std::mutex> lock(recorder.m);
            return !recorder.ticks.empty();
        });
        {
            std::lock_guard<std::mutex> lock(recorder.m);
            assert(recorder.starts.size() == 1 && recorder.starts[0].second == 10 && "the waited pass's stretch, as planned");
            assert(!recorder.ticks.empty() && recorder.ticks.back() == 5 && "its progress while it is still running");
        }
        {
            std::lock_guard<std::mutex> lock(m);
            release = true;
            cv.notify_all();
        }
        assert(first.get().size() == 10 && waiter.get().size() == 10);
        assert(reads == 1 && "served from the pass it waited for, not read again");
        // Ticks seen at most every 100 ms: whatever the last one was, the
        // bar does not go back, and the waiter is served once the pass
        // commits. (It may or may not have seen the final tick.)
        for (size_t i = 1; i < recorder.ticks.size(); ++i) {
            assert(recorder.ticks[i] > recorder.ticks[i - 1] && "never backwards");
        }
        assert(cache.plannedUnits("rekordbox", stick, Detail::Tracks) == 0);
        std::cout << "stage 15b (a pass in flight is planned, and a waiter shows its progress) OK\n";
    }
}

// Counts are remembered (#58): a count opens the catalog, and for
// OneLibrary that is a key derivation no token interrupts, so a planner
// asking for one catalog twice, or a rescan of an unchanged stick, must
// not open it twice. Forgotten when the catalog file's mtime moves and
// by an invalidation; the token is looked at before a count is made.
void rememberedCountCases()
{
    const std::string stick = "/stick/PIONEER";
    FakeReader reader;
    std::chrono::system_clock::time_point mtime{};
    LibraryCatalogCache cache(reader.stageFn(), [&](const std::string &, const std::string &) { return mtime; });
    std::map<std::string, int> counted;
    bool failNext = false;
    cache.setCountFnForTesting([&](const std::string &format, const std::string &) -> std::optional<size_t> {
        ++counted[format];
        if (failNext) {
            failNext = false;
            return std::nullopt;
        }
        return 10;
    });

    // What every planner does: plannedUnits(), then the rows on top.
    assert(cache.plannedUnits("onelibrary", stick, Detail::Full) == 40);
    assert(cache.countTracks("onelibrary", stick) == 10);
    assert(cache.countTracks("onelibrary", "/stick/PIONEER/") == 10 && "every spelling is one count");
    assert(counted["onelibrary"] == 1);
    // A rescan of the same catalog file plans from the remembered count.
    cache.tracksFor("onelibrary", stick, Detail::Full);
    assert(cache.plannedUnits("onelibrary", stick, Detail::Full) == 0);
    assert(cache.countTracks("onelibrary", stick) == 10);
    assert(counted["onelibrary"] == 1 && "a rescan of an unchanged catalog counts nothing");

    // A remembered count is returned under a stopped token; a new one is
    // not made.
    CancellationToken stopped;
    stopped.cancel();
    assert(cache.countTracks("onelibrary", stick, stopped) == 10);
    bool threw = false;
    try {
        cache.countTracks("engine", "/stick/Engine Library", stopped);
    } catch (const OperationCancelled &) {
        threw = true;
    }
    assert(threw && counted["engine"] == 0 && "a stop is seen before a count is made");
    threw = false;
    try {
        cache.plannedUnits("rekordbox", stick, Detail::Full, stopped);
    } catch (const OperationCancelled &) {
        threw = true;
    }
    assert(threw && counted["rekordbox"] == 0);

    // The catalog file changed: counted again, once.
    mtime += 1s;
    assert(cache.countTracks("onelibrary", stick) == 10);
    assert(cache.countTracks("onelibrary", stick) == 10);
    assert(counted["onelibrary"] == 2);
    // An invalidation forgets it too, and its mirror.
    cache.invalidateWithOneLibraryMirror("rekordbox", stick);
    cache.countTracks("onelibrary", stick);
    assert(counted["onelibrary"] == 3);
    // A failed count is remembered too (a OneLibrary that does not open
    // is not tried twice), until the catalog file changes.
    failNext = true;
    assert(!cache.countTracks("rekordbox", stick).has_value());
    assert(!cache.countTracks("rekordbox", stick).has_value());
    assert(counted["rekordbox"] == 1);
    mtime += 1s;
    assert(cache.countTracks("rekordbox", stick) == 10);
    assert(counted["rekordbox"] == 2);
    std::cout << "stage 16 (a count is made once per catalog state, after a look at the token) OK\n";
}

// Engine rows whose cover links name another stick have the covers of
// rekordbox's lists beside them (#644): a new export.pdb or exportLibrary.db
// makes the kept Engine list old, m.db unchanged. A library whose links name
// the stick itself does not depend on them, and is not read again.
void coversByRekordboxsListCase(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    // The fixture's links name STICK.
    for (const bool ownLinks : {false, true}) {
        const fs::path root =
            seabass::testing::scratchRoot() / "library_catalog_cache_test_covers" / (ownLinks ? "STICK" : "OTHER");
        fs::remove_all(root);
        fs::create_directories(root);
        fs::copy(fixture / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
        fs::copy(fixture / "engine", root / "Engine Library", fs::copy_options::recursive);
        const std::string engine = seabass::pathToUtf8(root / "Engine Library");
        int reads = 0;
        const auto realStage = LibraryCatalogCache::realStageForTesting();
        LibraryCatalogCache cache(
            [&](Detail stage, const std::string &format, const std::string &path,
                std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                seabass::application::ProgressReporter &progress, CancellationToken cancel) {
                reads += stage == Detail::Tracks ? 1 : 0;
                realStage(stage, format, path, tracks, notes, progress, std::move(cancel));
            },
            LibraryCatalogCache::realMtimeForTesting());
        assert(!cache.tracksFor("engine", engine, Detail::Tracks).empty() && reads == 1);
        cache.tracksFor("engine", engine, Detail::Tracks);
        assert(reads == 1 && "nothing changed: kept");
        int expected = 1;
        for (const char *list : {"export.pdb", "exportLibrary.db"}) {
            const fs::path file = root / "PIONEER" / "rekordbox" / list;
            fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(10));
            expected += ownLinks ? 0 : 1;
            assert(cache.heldStamp("engine", engine).held == ownLinks);
            cache.tracksFor("engine", engine, Detail::Tracks);
            if (reads != expected) {
                std::cerr << "FAIL case 644: after a new " << list << " Engine was read " << reads << " times, want "
                          << expected << "\n";
            }
            assert(reads == expected);
        }
        fs::remove_all(root);
    }
    std::cout << "case 644 (Engine's list is read again when rekordbox's lists its covers came from change) OK\n";
}

// A commit another program leaves in a database's -wal, the file itself as
// it was: the next read has it (#422). First with the writer still open,
// so the commit is never checkpointed into the file while the cache looks;
// then as a player pulled without ejecting leaves the stick, the commit in
// the -wal it left and nobody holding the database. Seabass's own read of
// that stick leaves the database and its -wal and -journal as they were
// (each format reads a copy when a -wal is there), so a second look is
// served from the cache.
void commitInTheLogCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_wal";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::copy(fixture / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", root / "Engine Library", fs::copy_options::recursive);
    const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");
    const std::string engine = seabass::pathToUtf8(root / "Engine Library");

    std::map<std::string, int> catalogReads;
    std::mutex readsMutex;
    const auto realStage = LibraryCatalogCache::realStageForTesting();
    LibraryCatalogCache cache(
        [&](Detail stage, const std::string &format, const std::string &path, std::vector<seabass::domain::Track> &tracks,
            LibraryCatalogCache::StageNotes &notes, seabass::application::ProgressReporter &progress,
            CancellationToken cancel) {
            if (stage == Detail::Tracks) {
                std::lock_guard<std::mutex> lock(readsMutex);
                ++catalogReads[format];
            }
            realStage(stage, format, path, tracks, notes, progress, std::move(cancel));
        },
        LibraryCatalogCache::realMtimeForTesting());
    const auto commented = [](const std::vector<seabass::domain::Track> &tracks, const std::string &comment) {
        return std::count_if(tracks.begin(), tracks.end(),
                             [&](const seabass::domain::Track &t) { return t.comment == comment; });
    };
    const auto sameFile = [](const fs::path &file, const std::string &bytes, fs::file_time_type time) {
        std::ifstream in(file, std::ios::binary);
        const std::string now((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return now == bytes && fs::last_write_time(file) == time;
    };
    const auto bytesOf = [](const fs::path &file) {
        std::ifstream in(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    bool stale = false;

    // OneLibrary's exportLibrary.db.
    {
        const std::string db = seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer);
        const seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
        seabass::infrastructure::onelibrary::SqlCipherDb log(lib, db, /*readOnly=*/false);
        log.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(db));
        log.exec("PRAGMA journal_mode=WAL;");
        log.exec("PRAGMA wal_autocheckpoint=0;");
        const auto before = cache.tracksFor("onelibrary", pioneer, Detail::Tracks);
        assert(!before.empty() && catalogReads["onelibrary"] == 1);
        const std::string bytes = bytesOf(seabass::pathFromUtf8(db));
        const auto time = fs::last_write_time(seabass::pathFromUtf8(db));
        log.exec("UPDATE content SET djComment = 'in the log alone 422' WHERE content_id = (SELECT min(content_id) FROM content);");
        assert(sameFile(seabass::pathFromUtf8(db), bytes, time) && "only the -wal of exportLibrary.db changed");
        const auto after = cache.tracksFor("onelibrary", pioneer, Detail::Tracks);
        std::cout << "case 422a: OneLibrary reads " << catalogReads["onelibrary"] << ", rows with the new comment "
                  << commented(after, "in the log alone 422") << "\n";
        if (commented(after, "in the log alone 422") != 1 || catalogReads["onelibrary"] != 2) {
            std::cerr << "FAIL case 422: a commit in exportLibrary.db's -wal is not read\n";
            stale = true;
        }
        log.exec("PRAGMA journal_mode=DELETE;");
    }
    // Engine's m.db, in WAL mode as a newer Engine DJ leaves it.
    {
        const std::string db = seabass::pathToUtf8(root / "Engine Library" / "Database2" / "m.db");
        sqlite3 *log = nullptr;
        assert(sqlite3_open(db.c_str(), &log) == SQLITE_OK);
        assert(sqlite3_exec(log, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;", nullptr, nullptr, nullptr)
               == SQLITE_OK);
        const auto before = cache.tracksFor("engine", engine, Detail::Tracks);
        assert(!before.empty() && catalogReads["engine"] == 1);
        const std::string bytes = bytesOf(seabass::pathFromUtf8(db));
        const auto time = fs::last_write_time(seabass::pathFromUtf8(db));
        assert(sqlite3_exec(log, "UPDATE Track SET comment = 'in the log alone 422' WHERE id = (SELECT min(id) FROM Track);",
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        assert(sameFile(seabass::pathFromUtf8(db), bytes, time) && "only the -wal of m.db changed");
        const auto after = cache.tracksFor("engine", engine, Detail::Tracks);
        std::cout << "case 422b: Engine reads " << catalogReads["engine"] << ", rows with the new comment "
                  << commented(after, "in the log alone 422") << "\n";
        if (commented(after, "in the log alone 422") != 1 || catalogReads["engine"] != 2) {
            std::cerr << "FAIL case 422: a commit in m.db's -wal is not read\n";
            stale = true;
        }
        sqlite3_close(log);
    }

    // Pulled without ejecting: the cache read the stick before, the
    // database file is unchanged, the commit is in the -wal alone.
    {
        const fs::path pulledRoot = seabass::testing::scratchRoot() / "library_catalog_cache_test_pulled";
        fs::remove_all(pulledRoot);
        fs::create_directories(pulledRoot);
        fs::copy(fixture / "rekordbox", pulledRoot / "PIONEER", fs::copy_options::recursive);
        fs::copy(fixture / "engine", pulledRoot / "Engine Library", fs::copy_options::recursive);
        const std::string pulledPioneer = seabass::pathToUtf8(pulledRoot / "PIONEER");
        const std::string pulledEngine = seabass::pathToUtf8(pulledRoot / "Engine Library");
        const std::string libraryDb =
            seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pulledPioneer);
        const std::string engineDb = seabass::pathToUtf8(pulledRoot / "Engine Library" / "Database2" / "m.db");
        namespace onelibrary = seabass::infrastructure::onelibrary;
        const onelibrary::SqlCipherLibrary lib;
        // Both in WAL mode, as the player left them before.
        {
            onelibrary::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(onelibrary::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA journal_mode=WAL;");
        }
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(engineDb.c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }
        catalogReads.clear();
        assert(!cache.tracksFor("onelibrary", pulledPioneer, Detail::Tracks).empty());
        assert(!cache.tracksFor("engine", pulledEngine, Detail::Tracks).empty());
        assert(catalogReads["onelibrary"] == 1 && catalogReads["engine"] == 1);

        seabass::testing::WalLeftBehind libraryLeft(seabass::pathFromUtf8(libraryDb));
        {
            onelibrary::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(onelibrary::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA wal_autocheckpoint=0;");
            db.exec("UPDATE content SET djComment = 'left by a player 422' WHERE content_id = (SELECT min(content_id) FROM content);");
            libraryLeft.takeLog();
        }
        libraryLeft.leaveAsPulled();
        seabass::testing::WalLeftBehind engineLeft(seabass::pathFromUtf8(engineDb));
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(engineDb.c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db,
                                "PRAGMA wal_autocheckpoint=0; UPDATE Track SET comment = 'left by a player 422' "
                                "WHERE id = (SELECT min(id) FROM Track);",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            engineLeft.takeLog();
            sqlite3_close(db);
        }
        engineLeft.leaveAsPulled();

        const auto pulledCase = [&](const char *name, const std::string &format, const std::string &path,
                                    const std::string &db, const seabass::testing::WalLeftBehind &left) {
            const auto stampBefore = seabass::infrastructure::StickDatabaseStamp::of(seabass::pathFromUtf8(db));
            const auto after = cache.tracksFor(format, path, Detail::Tracks);
            const auto stampAfter = seabass::infrastructure::StickDatabaseStamp::of(seabass::pathFromUtf8(db));
            const auto again = cache.tracksFor(format, path, Detail::Tracks);
            const bool untouched = stampAfter == stampBefore && left.databaseUnchanged()
                && !fs::exists(left.sidecar("-shm"));
            std::cout << "case 422 " << name << " pulled: reads " << catalogReads[format] << ", rows with the commit "
                      << commented(after, "left by a player 422") << ", stick untouched " << untouched
                      << ", second look a hit " << (commented(again, "left by a player 422") == 1) << "\n";
            if (commented(after, "left by a player 422") != 1 || catalogReads[format] != 2) {
                std::cerr << "FAIL case 422: a commit a player left in " << name << "'s -wal is not read\n";
                stale = true;
            }
            assert(untouched && "Seabass's read leaves the database, its -wal and -journal as they were");
            assert(catalogReads[format] == 2 && commented(again, "left by a player 422") == 1
                   && "a second look is served from the cache");
        };
        pulledCase("exportLibrary.db", "onelibrary", pulledPioneer, libraryDb, libraryLeft);
        pulledCase("m.db", "engine", pulledEngine, engineDb, engineLeft);
    }
    assert(!stale && "a commit in a database's -wal alone is read");
    std::cout << "case 422 (a commit in a database's -wal alone is read) OK\n";
}

// A file beside a database whose look fails (#422, S3): not taken for one
// that is not there, and a stamp with it equals none, not even one taken
// the same way, so nothing read is kept on it. A -wal that is a link to
// itself fails every look with ELOOP, with no permission changed.
// #522: the freshness stamp while another program has the catalog open.
// On FAT and exFAT under Windows such a program's writes leave the file's
// time as it was until it lets go. A commit in rollback mode still moves
// the database's change counter, in its first bytes; a commit after the
// -wal started over leaves the -wal's size and first bytes as they were,
// and a write inside export.pdb leaves its size and first page. Held, those
// two are compared by all of their content; held by nobody, the time
// counts as it always did and nothing is read whole.
void heldCatalogCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    using seabass::infrastructure::FileHolders;
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_held";
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
    const auto stamp = LibraryCatalogCache::realMtimeForTesting();
    bool allRight = true;
    const auto fail = [&allRight](const std::string &what) {
        std::cerr << "FAILED: held catalog, " << what << "\n";
        allRight = false;
    };
    const auto exec = [](sqlite3 *db, const char *sql) {
        char *message = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
            std::cerr << sql << ": " << (message ? message : "") << "\n";
            sqlite3_free(message);
            assert(false && "the statement ran");
        }
    };
    for (const auto holder : {FileHolders::Answer::Others, FileHolders::Answer::CannotTell, FileHolders::Answer::Nobody}) {
        const bool held = holder != FileHolders::Answer::Nobody;
        const std::string who = holder == FileHolders::Answer::Others ? "Engine DJ has it"
                              : holder == FileHolders::Answer::CannotTell ? "nobody can tell who has it"
                                                                          : "nobody has it";
        fs::remove_all(root);
        fs::create_directories(root);
        fs::copy(fixture / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
        fs::copy(fixture / "engine", root / "Engine Library", fs::copy_options::recursive);
        const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");
        const std::string engine = seabass::pathToUtf8(root / "Engine Library");
        const fs::path m = root / "Engine Library" / "Database2" / "m.db";
        const fs::path pdb = root / "PIONEER" / "rekordbox" / "export.pdb";
        seabass::infrastructure::fileTimeHooksForTesting() = {[old](const fs::path &, fs::file_time_type) { return old; }, {}};
        // At first m.db alone: Engine's stamp is of rekordbox's lists as well
        // (#644), and an open export.pdb is read whole.
        bool mdbAlone = true;
        seabass::infrastructure::whoHasOpenForTesting() = [holder, &mdbAlone](const std::string &path) -> std::optional<FileHolders> {
            if (mdbAlone && path.find("m.db") == std::string::npos) {
                return FileHolders{FileHolders::Answer::Nobody, {}};
            }
            FileHolders answer{holder, {}};
            if (holder == FileHolders::Answer::Others) {
                answer.others = {{4242, "Engine DJ"}};
            }
            return answer;
        };

        // m.db in rollback mode: the change counter tells, nothing is read whole.
        sqlite3 *other = nullptr;
        assert(sqlite3_open_v2(seabass::pathToUtf8(m).c_str(), &other, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        exec(other, "PRAGMA journal_mode=DELETE; CREATE TABLE Held522 (a)");
        std::uint64_t read = seabass::infrastructure::undoFingerprintBytesRead();
        const auto rollbackWas = stamp("engine", engine);
        exec(other, "INSERT INTO Held522 VALUES (1)");
        if (stamp("engine", engine) == rollbackWas) {
            fail(who + ", m.db in rollback mode committed with its time kept: the stamp is the same");
        }
        if (seabass::infrastructure::undoFingerprintBytesRead() != read) {
            fail(who + ", m.db in rollback mode: read whole");
        }
        mdbAlone = false;

        // m.db in WAL mode, the -wal started over: only its content tells.
        exec(other, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0");
        exec(other, "BEGIN; WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200) "
                    "INSERT INTO Held522 SELECT randomblob(3000) FROM n; COMMIT");
        exec(other, "PRAGMA wal_checkpoint(PASSIVE)");
        exec(other, "INSERT INTO Held522 VALUES (2)");
        const auto walWas = stamp("engine", engine);
        exec(other, "INSERT INTO Held522 VALUES (3)");
        read = seabass::infrastructure::undoFingerprintBytesRead();
        const bool walSame = stamp("engine", engine) == walWas;
        if (held && walSame) {
            fail(who + ", m.db in WAL mode committed after the -wal started over, its size and time kept: the stamp is the same");
        }
        if (!held && (!walSame || seabass::infrastructure::undoFingerprintBytesRead() != read)) {
            fail(who + ", m.db in WAL mode: not stamped by its size and time alone");
        }
        sqlite3_close(other);

        // export.pdb written inside, its size and time kept.
        const auto pdbWas = stamp("rekordbox", pioneer);
        {
            std::fstream out(pdb, std::ios::binary | std::ios::in | std::ios::out);
            out.seekg(static_cast<std::streamoff>(fs::file_size(pdb) / 2));
            char byte = 0;
            out.get(byte);
            out.seekp(static_cast<std::streamoff>(fs::file_size(pdb) / 2));
            out.put(static_cast<char>(byte ^ 0x5a));
        }
        read = seabass::infrastructure::undoFingerprintBytesRead();
        const bool pdbSame = stamp("rekordbox", pioneer) == pdbWas;
        if (held && pdbSame) {
            fail(who + ", export.pdb written inside with its size and time kept: the stamp is the same");
        }
        if (!held && (!pdbSame || seabass::infrastructure::undoFingerprintBytesRead() != read)) {
            fail(who + ", export.pdb: not stamped by its size and time alone");
        }
        seabass::infrastructure::whoHasOpenForTesting() = nullptr;
        seabass::infrastructure::fileTimeHooksForTesting() = {};
    }
    fs::remove_all(root);
    assert(allRight && "a catalog another program has open is not taken for the one cached by its time");
    std::cout << "case 522 (the freshness stamp while another program has the catalog open) OK\n";
}

void lookFailedCase()
{
    namespace fs = std::filesystem;
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_look";
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path db = root / "m.db";
    {
        std::ofstream out(db, std::ios::binary);
        out << std::string(4096, 'x');
    }
    fs::path wal = db;
    wal += "-wal";
    std::error_code ec;
    fs::create_symlink(wal.filename(), wal, ec);
    if (ec) {
        std::cout << "SKIP case 422 S3: no symbolic link here (" << ec.message() << ")\n";
        fs::remove_all(root);
        return;
    }
    using seabass::infrastructure::StickDatabaseStamp;
    const StickDatabaseStamp one = StickDatabaseStamp::of(db);
    const StickDatabaseStamp two = StickDatabaseStamp::of(db);
    std::cout << "case 422 S3: equal " << (one == two) << ", same as far as read " << one.sameAsFarAsRead(two)
              << "\n";
    if (one == two || one.sameAsFarAsRead(two)) {
        std::cerr << "FAIL case 422 S3: a -wal whose look fails counts as unchanged\n";
    }
    assert(!(one == two) && !one.sameAsFarAsRead(two) && "a stamp that could not be taken equals none");
    fs::remove_all(root);
    std::cout << "case 422 S3 (a file whose look fails is not unchanged) OK\n";
}

// A player that stores a pad writes the track's analysis file and
// neither catalog file (XDJ-RX2, OMNIS-DUO, CDJ-3000X; see
// docs/onelibrary-format.md). An entry holding cues read from those
// files is stale once one of them moves, for rekordbox and OneLibrary
// both. Over a real copy of the fixture (no hard links: the touch must
// not reach the committed files).
void analysisFileFreshnessCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_analysis";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::copy(fixture / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
    const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");

    std::map<std::string, int> catalogReads;
    std::mutex readsMutex;
    const auto realStage = LibraryCatalogCache::realStageForTesting();
    LibraryCatalogCache cache(
        [&](Detail stage, const std::string &format, const std::string &path, std::vector<seabass::domain::Track> &tracks,
            LibraryCatalogCache::StageNotes &notes, seabass::application::ProgressReporter &progress,
            CancellationToken cancel) {
            if (stage == Detail::Tracks) {
                std::lock_guard<std::mutex> lock(readsMutex);
                ++catalogReads[format];
            }
            realStage(stage, format, path, tracks, notes, progress, std::move(cancel));
        },
        LibraryCatalogCache::realMtimeForTesting());

    // The window is measured on a clock the test moves: however slow the
    // machine, a read never outlasts it, and stepping past it never
    // sleeps.
    std::atomic<std::int64_t> fakeNowMs{1000000};
    cache.setNowFnForTesting(
        [&] { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(fakeNowMs.load())); });
    const auto pastTheWindow = [&] {
        fakeNowMs += (LibraryCatalogCache::analysisCheckWindow() + 1ms).count();
    };

    for (const std::string format : {"rekordbox", "onelibrary"}) {
        const auto tracks = cache.tracksFor(format, pioneer, Detail::Cues);
        assert(!tracks.empty());
        const auto named = std::find_if(tracks.begin(), tracks.end(),
                                        [](const seabass::domain::Track &t) { return !t.analysisFile.empty(); });
        assert(named != tracks.end());
        assert(catalogReads[format] == 1);

        // Within the window of the read, nothing is checked.
        int checks = cache.analysisChecksForTesting();
        assert(cache.plannedUnits(format, pioneer, Detail::Cues) == 0);
        cache.tracksFor(format, pioneer, Detail::Cues);
        assert(cache.analysisChecksForTesting() == checks && "a read just made stands for the window");

        // Past it, the first request for cues checks, timed, and the
        // requests of the same burst do not check again.
        pastTheWindow();
        const auto before = std::chrono::steady_clock::now();
        assert(cache.plannedUnits(format, pioneer, Detail::Cues) == 0);
        const auto took = std::chrono::steady_clock::now() - before;
        assert(cache.analysisChecksForTesting() == checks + 1);
        cache.tracksFor(format, pioneer, Detail::Cues);
        cache.plannedUnits(format, pioneer, Detail::Full);
        assert(cache.analysisChecksForTesting() == checks + 1 && "two requests within the window check once");
        assert(catalogReads[format] == 1 && "an unchanged stick is served from the cache");

        // A request for Tracks alone never checks, and past the window it
        // does not vouch for the cues it carries.
        pastTheWindow();
        checks = cache.analysisChecksForTesting();
        const auto tracksOnly = cache.stagedTracksFor(format, pioneer, Detail::Tracks);
        assert(cache.plannedUnits(format, pioneer, Detail::Tracks) == 0);
        assert(cache.analysisChecksForTesting() == checks && "a Tracks request does not check the analysis files");
        assert(tracksOnly.stage == Detail::Tracks && !tracksOnly.tracks.empty());

        // One analysis file moves, as a player's pad store moves it. The
        // track's .DAT: the legacy list a player reads hot cues from.
        const std::string rel = named->analysisFile.substr(named->analysisFile.find("/USBANLZ/") + 1);
        const fs::path dat = root / "PIONEER" / seabass::pathFromUtf8(rel);
        assert(fs::exists(dat));
        fs::last_write_time(dat, fs::last_write_time(dat) + 1min);
        pastTheWindow();
        // A stop gives the check up and leaves the entry as it is for
        // that call (the caller is stopping anyway).
        CancellationToken stopped;
        stopped.cancel();
        assert(cache.plannedUnits(format, pioneer, Detail::Cues, stopped) == 0
               && "a stopped check takes the entry as fresh");
        const auto planned = cache.plannedUnits(format, pioneer, Detail::Cues);
        assert(planned.has_value() && *planned > 0 && "a moved analysis file makes the entry stale");
        cache.tracksFor(format, pioneer, Detail::Cues);
        assert(catalogReads[format] == 2 && "and the next request reads the catalog and its cues again");
        assert(cache.plannedUnits(format, pioneer, Detail::Cues) == 0 && "and is fresh after that");
        std::cout << "stage 17 (" << format << ": a moved analysis file makes the entry stale, checked once per "
                  << "window and never for Tracks; the check took "
                  << std::chrono::duration_cast<std::chrono::microseconds>(took).count() << " us over "
                  << tracks.size() << " rows) OK\n";
    }

    // #628: the stick pulled, its catalogs dropped with it, and back. The
    // files listed before are compared, whether or not a database moved.
    const std::string stick = seabass::pathToUtf8(root);
    const CancellationToken goesOn;
    for (const std::string format : {"rekordbox", "onelibrary"}) {
        cache.invalidateEveryCatalogOn(stick);
        cache.invalidateEveryCatalogOn(stick);
        assert(cache.analysisFilesChangedWhileAway(stick, goesOn) == false && "nothing listed, nothing said");
        const auto tracks = cache.tracksFor(format, pioneer, Detail::Cues);
        const auto named = std::find_if(tracks.begin(), tracks.end(),
                                        [](const seabass::domain::Track &t) { return !t.analysisFile.empty(); });
        assert(named != tracks.end());
        cache.invalidateEveryCatalogOn(stick);
        assert(cache.analysisFilesChangedWhileAway(stick, goesOn) == false && "back as it was");

        cache.tracksFor(format, pioneer, Detail::Cues);
        cache.invalidateEveryCatalogOn(stick);
        const std::string rel = named->analysisFile.substr(named->analysisFile.find("/USBANLZ/") + 1);
        const fs::path dat = root / "PIONEER" / seabass::pathFromUtf8(rel);
        // FAT gives it back in steps of two seconds.
        fs::last_write_time(dat, fs::last_write_time(dat) + 1500ms);
        assert(cache.analysisFilesChangedWhileAway(stick, goesOn) == false && "the same file, its time rounded");
        cache.tracksFor(format, pioneer, Detail::Cues);
        cache.invalidateEveryCatalogOn(stick);
        fs::last_write_time(dat, fs::last_write_time(dat) + 1min);
        CancellationToken pulledAgain;
        pulledAgain.cancel();
        assert(!cache.analysisFilesChangedWhileAway(stick, pulledAgain).has_value() && "stopped: not known");
        assert(cache.analysisFilesChangedWhileAway(stick, goesOn) == true && "a player stored a cue in it");
        const int checks = cache.analysisChecksForTesting();
        assert(cache.analysisFilesChangedWhileAway(stick, goesOn) == true);
        assert(cache.analysisChecksForTesting() == checks && "looked at once for all pages");
        std::cout << "stage 17b (" << format << ": an analysis file changed while the stick was away) OK\n";
    }
    fs::remove_all(root);
}

// The plan covers what the passes announce, on a real catalog and on one
// with no tracks: a page that plans its one bar with plannedUnits() (#58)
// folds every stretch the passes announce into it, and on PhasedProgress
// a stretch of n moves the bar n and one of no count moves it 1. A plan
// short of that ends the bar before the work does. Each stage alone, for
// all three catalogs, over copies of the fixture and over the same
// catalogs with no tracks: export.pdb's tracks table cut to its header
// page, OneLibrary's content emptied, a new Engine database. The empty
// ones use exactly their plan. The fixture's plan is never short, though
// it is not exact: the cue and file checks skip rows that need none.
void plannedUnitsMatchThePassesCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_planned_units";
    fs::remove_all(root);
    const fs::path full = root / "full";
    const fs::path empty = root / "empty";
    fs::create_directories(full);
    fs::copy(fixture / "rekordbox", full / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", full / "Engine Library", fs::copy_options::recursive);
    seabass::testing::makeEmptyLibrary(fixture, empty);

    // Every label a pass announces, each with a weight of its own: a
    // weighted plan that names a stretch other than the passes do, or
    // misses one, comes out unlike the units the passes use.
    const seabass::application::StretchWeights weights{
        {"Scanning rekordbox tracks", 2}, {"Reading rekordbox cues", 30}, {"Scanning Engine tracks", 5},
        {"Reading Engine cues", 7},       {"Reading OneLibrary", 3},       {"Reading OneLibrary cues", 11},
        {"Checking files", 13},           {"Checking cover files", 17},
    };
    // Each stretch a pass announces takes the span the plan holds for it,
    // in order: one with no span in the plan would be laid onto the bar
    // by a guess.
    struct Units : seabass::application::ProgressReporter
    {
        explicit Units(seabass::application::BarPlan p) : plan(std::move(p)) {}
        seabass::application::BarPlan plan;
        size_t used = 0;
        size_t weighed = 0;
        bool everyLabelKnown = true;
        bool everyStretchPlanned = true;
        std::vector<std::string> stretches;
        void start(const std::string &label, size_t total) override
        {
            used += std::max<size_t>(total, 1);
            const auto span = plan.take(label);
            everyStretchPlanned = everyStretchPlanned && span.has_value();
            weighed += span.value_or(0);
            everyLabelKnown = everyLabelKnown && plan.weights().weightOf(label) != 1;
            stretches.push_back(label + " " + std::to_string(total));
        }
        void tick(size_t) override {}
        void finish() override {}
        void warn(const std::string &) override {}
    };

    bool agree = true;
    for (const fs::path &stick : {full, empty}) {
        const bool isEmpty = stick == empty;
        for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
            const std::string path = seabass::pathToUtf8(stick / (format == "engine" ? "Engine Library" : "PIONEER"));
            LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(),
                                      LibraryCatalogCache::realMtimeForTesting());
            const auto rows = cache.countTracks(format, path);
            assert(rows.has_value() && (*rows == 0) == isEmpty);
            for (const Detail detail : {Detail::Tracks, Detail::Cues, Detail::Full}) {
                const auto planned = cache.plannedUnits(format, path, detail);
                seabass::application::BarPlan plan(weights);
                const auto weighedPlan = cache.plannedUnits(format, path, detail, CancellationToken::none(), &plan);
                assert(planned.has_value() && weighedPlan.has_value());
                Units units(std::move(plan));
                cache.tracksFor(format, path, detail, units);
                std::cout << "  " << (isEmpty ? "empty " : "full ") << format << " stage "
                          << static_cast<int>(detail) << ": planned " << *planned << ", used " << units.used << " (";
                for (size_t i = 0; i < units.stretches.size(); ++i) {
                    std::cout << (i ? ", " : "") << units.stretches[i];
                }
                std::cout << "), weighed: planned " << *weighedPlan << ", used " << units.weighed << "\n";
                agree = agree && (isEmpty ? units.used == *planned : units.used <= *planned);
                // Every stretch takes its own span, so together they take
                // the whole plan, whatever each counted.
                agree = agree && units.everyLabelKnown && units.everyStretchPlanned && units.weighed == *weighedPlan;
            }
        }
    }
    assert(agree && "an empty library uses its plan, no stage runs past it, and every stretch takes its planned span");

    // heldInScope(): a playlist's size from the tracks the cache holds,
    // nothing before it holds any, and nothing once the catalog file has
    // changed under them.
    {
        const std::string pioneer = seabass::pathToUtf8(full / "PIONEER");
        LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(),
                                  LibraryCatalogCache::realMtimeForTesting());
        const auto tracks = cache.tracksFor("rekordbox", pioneer, Detail::Tracks);
        std::string playlist;
        for (const auto &track : tracks) {
            if (!track.playlists.empty()) {
                playlist = track.playlists.front().name;
                break;
            }
        }
        assert(!playlist.empty() && "the fixture's tracks are on playlists");
        const auto scope = seabass::domain::TrackScope::playlist(playlist);
        const size_t members = seabass::domain::filterByScope(tracks, scope).size();
        assert(cache.heldInScope("rekordbox", pioneer, scope) == members && "counted from the tracks held");
        LibraryCatalogCache cold(LibraryCatalogCache::realStageForTesting(),
                                 LibraryCatalogCache::realMtimeForTesting());
        assert(!cold.heldInScope("rekordbox", pioneer, scope).has_value() && "nothing held, nothing counted");
        const fs::path pdb = full / "PIONEER" / "rekordbox" / "export.pdb";
        fs::last_write_time(pdb, fs::last_write_time(pdb) + std::chrono::seconds(5));
        assert(!cache.heldInScope("rekordbox", pioneer, scope).has_value() && "a catalog changed since is not taken");
    }

    // A pass another reader finishes between the plan and the read (the
    // prefetch, say): the read then announces nothing, and its plan is
    // paid when the read is settled, so the bar stands at the end of the
    // read's share before the next one begins, not short of it until the
    // end. Made certain here by finishing the read before it is asked for.
    {
        struct Ticks : seabass::application::ProgressReporter
        {
            std::vector<size_t> ticks;
            void start(const std::string &, size_t) override {}
            void tick(size_t current) override { ticks.push_back(current); }
            void finish() override {}
            void warn(const std::string &) override {}
        };
        const std::string pioneer = seabass::pathToUtf8(full / "PIONEER");
        LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(),
                                  LibraryCatalogCache::realMtimeForTesting());
        seabass::application::BarPlan plan(weights);
        const auto planned = cache.plannedUnits("rekordbox", pioneer, Detail::Full, CancellationToken::none(), &plan);
        assert(planned.has_value() && *planned > 0);
        cache.tracksFor("rekordbox", pioneer, Detail::Full);  // finished meanwhile
        Ticks ticks;
        seabass::application::PhasedProgress bar(ticks, "Reading", *planned + 1);
        seabass::application::WeightedStretches read(bar, std::move(plan));
        cache.tracksFor("rekordbox", pioneer, Detail::Full, read);
        assert(ticks.ticks.empty() && "the finished read announces nothing");
        read.settle();
        assert(!ticks.ticks.empty() && ticks.ticks.back() == *planned
               && "the read's whole plan is paid when it is settled, not at the end");
    }
    fs::remove_all(root);
    std::cout << "stage 19 (plannedUnits() is what the passes use, for a library with tracks and one without) OK\n";
}

#ifdef SEABASS_TEST_HAVE_PROBE
// Engine's cues come with the Tracks stage, at the reader's 44.1 kHz
// guess for a row the player has not analysed yet (no sample rate
// recorded). The Cues stage asks each such row's file, through the
// stick's metadata cache, and only for rows with a cue or a loop. Over a
// copy of the fixture with a 48 kHz MP3 planted at the path of each of
// its 1317 .mp3 rows (the other 247 are .m4a and .mp4, left absent):
// of its 1212 rows with no trackData, 23 carry a cue or a loop, two of
// them .m4a files this copy does not have (ids 79 and 100). So the Tracks
// stage probes nothing, the Cues stage probes 23 files and caches the 21
// that answer, and every other row reads as the Tracks stage read it.
// Row 17 (Contents/a074e2.mp3) has one hot cue, pad 1 at sample
// 435487.5: 9875 ms at 44.1 kHz, 9072.65625 ms at 48 kHz.
//
// With the MP3 cue timing correction off (#50): this case is the sample
// rate path, and with it on the Cues stage also asks the lead-in of every
// cued MP3 row, analysed or not (38 files here instead of 21), and moves
// the planted MP3s' cues by their lead-in.
void engineSampleRateCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(false);
    struct Restore
    {
        ~Restore() { seabass::domain::MatchingPolicy::reset(); }
    } restore;
    using seabass::domain::Track;
    const fs::path stick = seabass::testing::scratchRoot() / "library_catalog_cache_test_sample_rates";
    fs::remove_all(stick);
    fs::create_directories(stick);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const std::string engine = seabass::pathToUtf8(stick / "Engine Library");
    const fs::path metadataCache = stick / "Seabass" / "caches" / "metadata.jsonl";

    int catalogReads = 0;
    const auto realStage = LibraryCatalogCache::realStageForTesting();
    LibraryCatalogCache cache(
        [&](Detail stage, const std::string &format, const std::string &path, std::vector<Track> &tracks,
            LibraryCatalogCache::StageNotes &notes, seabass::application::ProgressReporter &progress,
            CancellationToken cancel) {
            if (stage == Detail::Tracks) {
                ++catalogReads;
            }
            realStage(stage, format, path, tracks, notes, progress, std::move(cancel));
        },
        LibraryCatalogCache::realMtimeForTesting());
    std::atomic<std::int64_t> fakeNowMs{1000000};
    cache.setNowFnForTesting(
        [&] { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(fakeNowMs.load())); });
    const auto byId = [](const std::vector<Track> &tracks, const std::string &id) -> const Track & {
        const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const Track &t) { return t.sourceId == id; });
        assert(it != tracks.end());
        return *it;
    };

    const auto atTracks = cache.tracksFor("engine", engine, Detail::Tracks);
    assert(atTracks.size() == 1564);
    size_t planted = 0;
    for (const Track &t : atTracks) {
        if (seabass::pathFromUtf8(t.filePath).extension() == ".mp3") {
            seabass::test_fixture::mp3::writeMp3(seabass::pathFromUtf8(t.filePath), 10, true, 48000);
            ++planted;
        }
    }
    assert(planted == 1317 && "an MP3 at every .mp3 row's path: the rows not asked about could answer too");
    assert(!fs::exists(metadataCache) && "the Tracks stage opens no audio file");
    assert(byId(atTracks, "17").cues.size() == 1 && byId(atTracks, "17").cues[0].positionMs == 9875.0);

    const auto atCues = cache.tracksFor("engine", engine, Detail::Cues);
    assert(atCues.size() == atTracks.size());
    assert(catalogReads == 1 && "the Cues stage worked on the Tracks stage's rows");
    std::vector<std::string> lines;
    {
        std::ifstream in(metadataCache, std::ios::binary);
        assert(in && "the Cues stage saved what it probed");
        for (std::string line; std::getline(in, line);) {
            if (!line.empty()) {
                lines.push_back(line);
            }
        }
    }
    assert(lines.size() == 21 && "the 21 rows with cues, no rate and a readable file; nothing else");
    for (const std::string &line : lines) {
        assert(line.find("\"samplerate\":\"48000\"") != std::string::npos);
    }
    const auto row17 = std::find_if(lines.begin(), lines.end(), [](const std::string &line) {
        return line.find("\"path\":\"Engine Library/Contents/a074e2.mp3\"") != std::string::npos;
    });
    assert(row17 != lines.end());
    assert(byId(atCues, "17").cues.size() == 1 && byId(atCues, "17").cues[0].positionMs == 9072.65625);
    // No file, no answer: the guess stays.
    assert(byId(atCues, "79").cues.size() == 3);
    assert(byId(atCues, "79").cues[0].positionMs == byId(atTracks, "79").cues[0].positionMs);
    size_t moved = 0;
    for (size_t i = 0; i < atCues.size(); ++i) {
        assert(atCues[i].sourceId == atTracks[i].sourceId && atCues[i].cues.size() == atTracks[i].cues.size());
        bool same = true;
        for (size_t c = 0; c < atCues[i].cues.size(); ++c) {
            same = same && atCues[i].cues[c].positionMs == atTracks[i].cues[c].positionMs;
        }
        moved += same ? 0 : 1;
    }
    assert(moved == 21 && "exactly the rows whose file answered moved");
    assert(cache.tracksFor("engine", engine, Detail::Cues).size() == 1564 && catalogReads == 1
           && "looking up the rates left the entry fresh");
    std::cout << "stage 18 (Engine: the Cues stage asks the file's rate for the 23 rows with cues and no rate, "
                 "caches the 21 that answer, moves only theirs) OK\n";

    // The next pass answers from the cache, not the file: the entry says
    // 44.1 kHz for row 17's file (size and mtime as they are), and row 17
    // reads at 44.1 kHz. Nothing is probed, so nothing is written back.
    std::string edited;
    for (const std::string &line : lines) {
        std::string copy = line;
        if (copy == *row17) {
            const std::string at48k = "\"samplerate\":\"48000\"";
            copy.replace(copy.find(at48k), at48k.size(), "\"samplerate\":\"44100\"");
        }
        edited += copy + "\n";
    }
    {
        std::ofstream out(metadataCache, std::ios::binary | std::ios::trunc);
        out << edited;
    }
    cache.invalidate("engine", engine);
    const auto again = cache.tracksFor("engine", engine, Detail::Cues);
    assert(catalogReads == 2);
    assert(byId(again, "17").cues[0].positionMs == 9875.0 && "the cached rate, not the file's");
    {
        std::ifstream in(metadataCache, std::ios::binary);
        const std::string after((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(after == edited && "every answer came from the cache: no probe, no save");
    }
    std::cout << "stage 19 (Engine: a cached rate is used without opening the file) OK\n";

    // The missing file of row 79 is put on the stick, which moves nothing in
    // m.db (#437): the cues that were at a guess are read again, at its rate.
    const auto pastTheWindow = [&] { fakeNowMs += (LibraryCatalogCache::analysisCheckWindow() + 1ms).count(); };
    assert(seabass::domain::anyCueAtAGuess(byId(again, "79").cues));
    pastTheWindow();
    cache.tracksFor("engine", engine, Detail::Cues);
    assert(catalogReads == 2 && "nothing changed: served from the cache");
    seabass::testing::writeFileAtRate(seabass::pathFromUtf8(byId(again, "79").filePath), 48000);
    pastTheWindow();
    const auto back = cache.tracksFor("engine", engine, Detail::Cues);
    assert(catalogReads == 3 && "a file that came back makes the entry stale");
    assert(!seabass::domain::anyCueAtAGuess(byId(back, "79").cues));
    for (size_t c = 0; c < byId(back, "79").cues.size(); ++c) {
        assert(closeTo(byId(back, "79").cues[c].positionMs, byId(again, "79").cues[c].positionMs * 44100.0 / 48000.0));
    }
    std::cout << "stage 19b (Engine: a row's file back on the stick has its cues read again) OK\n";
    cache.invalidate("engine", engine);
    fs::remove_all(stick);
}

// A damaged song: Engine lists it with a cue, and there is no length to be
// found in it. TagLib searches such a file to its end, so one full read
// asks it once, for the rate, the lead-in and the length together, and the
// next full read not at all, until the file changes.
void songWithoutLengthCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    using seabass::domain::Track;
    using seabass::infrastructure::audio::tagLibProbesForTesting;
    const fs::path stick = seabass::testing::scratchRoot() / "library_catalog_cache_test_no_length";
    fs::remove_all(stick);
    fs::create_directories(stick);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const std::string engine = seabass::pathToUtf8(stick / "Engine Library");
    // The one audio file of this copy, row 17's, which has a hot cue.
    const fs::path song = stick / "Engine Library" / "Contents" / "a074e2.mp3";
    fs::create_directories(song.parent_path());
    {
        std::ofstream out(song, std::ios::binary);
        out << std::string(50000, '\0');
    }
    const auto writtenHoursAgo = [&song](int hours) {
        fs::last_write_time(song, fs::file_time_type::clock::now() - std::chrono::hours(hours));
    };
    writtenHoursAgo(3);

    LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(), LibraryCatalogCache::realMtimeForTesting());
    const auto fullRead = [&] {
        cache.invalidate("engine", engine);
        const auto tracks = cache.tracksFor("engine", engine, Detail::Full);
        const auto it = std::find_if(tracks.begin(), tracks.end(), [](const Track &t) { return t.sourceId == "17"; });
        assert(it != tracks.end());
        return *it;
    };
    std::uint64_t before = tagLibProbesForTesting();
    const Track first = fullRead();
    assert(tagLibProbesForTesting() - before == 1 && "one search for the rate, the lead-in and the length");
    assert(!first.durationIsProbed && first.fileSizeBytes == 50000 && "no length, and the file is there");

    before = tagLibProbesForTesting();
    const Track second = fullRead();
    assert(tagLibProbesForTesting() == before && "the next read searches nothing");
    assert(second.durationSeconds == first.durationSeconds && !second.durationIsProbed);
    assert(second.fileSizeBytes == first.fileSizeBytes);
    assert(second.cues.size() == first.cues.size() && second.cues[0].positionMs == first.cues[0].positionMs);

    // The song is copied onto the stick again, whole this time.
    seabass::test_fixture::mp3::writeMp3(song, 40, true, 48000);
    writtenHoursAgo(2);
    before = tagLibProbesForTesting();
    const Track whole = fullRead();
    assert(tagLibProbesForTesting() - before == 1 && "a changed file is asked again, once for all three");
    assert(whole.durationSeconds > 0.0);

    // Again, but the whole song has the size and the time of the damaged
    // one: its length and its lead-in are found all the same.
    std::string bytes;
    {
        std::ifstream in(song, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    assert(bytes.size() > 3 * 4096);
    const auto time = fs::file_time_type::clock::now() - std::chrono::hours(1);
    const auto put = [&](const std::string &content) {
        {
            std::ofstream out(song, std::ios::binary | std::ios::trunc);
            out << content;
        }
        fs::last_write_time(song, time);
    };
    put(std::string(bytes.size(), '\0'));
    const Track damagedAgain = fullRead();
    assert(damagedAgain.engineCueWriteShiftMs == 0.0 && !damagedAgain.durationIsProbed);
    put(bytes);
    const Track mended = fullRead();
    assert(whole.engineCueWriteShiftMs != 0.0 && "the song has a lead-in that moves its cues");
    assert(mended.durationSeconds == whole.durationSeconds && mended.durationIsProbed);
    assert(mended.engineCueWriteShiftMs == whole.engineCueWriteShiftMs);
    assert(mended.cues.size() == whole.cues.size() && mended.cues[0].positionMs == whole.cues[0].positionMs);
    std::cout << "stage 20 (a song without a length is searched once, and again when it changed) OK\n";
    cache.invalidate("engine", engine);
    fs::remove_all(stick);
}
#endif

// Browsing a full stick backup (#258): an Engine row with cues but no
// recorded sample rate (a track the player has not analysed yet) is placed
// at the reader's 44.1 kHz guess when its audio file cannot be probed, and
// a browsed backup's audio is no file on disk -- only in the archive. The
// Cues stage now reads the rate from the file's first bytes out of the
// archive. Two rows made here, each with one cue at sample 2,880,000:
// 60,000 ms at the files' 48 kHz, 65,306.8 ms at the 44.1 kHz guess.
void browsedBackupSampleRateCase()
{
    namespace fs = std::filesystem;
    seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(false);
    struct Restore
    {
        ~Restore() { seabass::domain::MatchingPolicy::reset(); }
    } restore;
    using seabass::domain::Track;

    const fs::path scratch = seabass::testing::scratchRoot() / "library_catalog_cache_test_browsed_rates";
    fs::remove_all(scratch);
    const fs::path stick = scratch / "rate-stick";
    fs::create_directories(stick / "Contents");
    const fs::path engine = stick / "Engine Library";
    {
        auto db = djinterop::engine::create_database(seabass::pathToUtf8(engine));
        djinterop::track_snapshot mp3Row;
        mp3Row.title = "mp3row";
        mp3Row.relative_path = "../Contents/unanalysed.mp3";
        std::vector<std::optional<djinterop::hot_cue>> cues(8);
        cues[0] = djinterop::hot_cue{"", 2880000.0, djinterop::pad_color{}};
        mp3Row.hot_cues = cues;
        db.create_track(mp3Row);

        djinterop::track_snapshot flacRow;
        flacRow.title = "flacrow";
        flacRow.relative_path = "../Contents/unanalysed.flac";
        flacRow.main_cue = 2880000.0;
        db.create_track(flacRow);
    }
    seabass::test_fixture::mp3::writeMp3(stick / "Contents" / "unanalysed.mp3", 10, true, 48000);
    {
        std::ofstream out(stick / "Contents" / "unanalysed.flac", std::ios::binary);
        out << flacBytesAt(48000);
    }

    // The same library through a full stick backup: the catalog is
    // extracted, the audio stays in the archive.
    const fs::path archive = scratch / "rate-stick.zip";
    writeFullBackupOf(archive, stick);
    const fs::path browsed = scratch / "browsed";
    const auto opened = seabass::application::OpenStickBackup::execute(archive, browsed);
    assert(opened.error.empty());
    assert(!fs::exists(browsed / "Contents" / "unanalysed.mp3") && "the audio is not extracted");

    const auto cueOf = [](const std::vector<Track> &tracks, const std::string &title) {
        const auto it = std::find_if(tracks.begin(), tracks.end(),
                                     [&](const Track &t) { return t.title == title; });
        assert(it != tracks.end() && !it->cues.empty());
        return it->cues.front().positionMs;
    };
    constexpr double at48k = 2880000.0 / 48000.0 * 1000.0;    // 60000 ms
    constexpr double atGuess = 2880000.0 / 44100.0 * 1000.0;  // 65306.8 ms
    {
        LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(),
                                  LibraryCatalogCache::realMtimeForTesting());
        const auto onStick = cache.tracksFor("engine", seabass::pathToUtf8(engine), Detail::Cues);
        assert(closeTo(cueOf(onStick, "mp3row"), at48k) && "on the stick, the file answers 48 kHz");
        assert(closeTo(cueOf(onStick, "flacrow"), at48k));
    }
    {
        LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(),
                                  LibraryCatalogCache::realMtimeForTesting());
        const auto inBackup =
            cache.tracksFor("engine", seabass::pathToUtf8(browsed / "Engine Library"), Detail::Cues);
        std::cout << "  browsed backup: the mp3 row reads " << cueOf(inBackup, "mp3row") << " ms, the flac row "
                  << cueOf(inBackup, "flacrow") << " ms (48 kHz: " << at48k << ", the 44.1 kHz guess: " << atGuess
                  << ")" << std::endl;
        assert(closeTo(cueOf(inBackup, "mp3row"), at48k)
               && "the archive's MP3 says 48 kHz, not the 44.1 kHz guess");
        assert(closeTo(cueOf(inBackup, "flacrow"), at48k)
               && "the archive's FLAC says 48 kHz, not the 44.1 kHz guess");
        assert(std::fabs(cueOf(inBackup, "mp3row") - atGuess) > 1000.0);
        assert(std::fabs(cueOf(inBackup, "flacrow") - atGuess) > 1000.0);
    }
    // The archive stays open for the next read until it is let go of, as the
    // app does on closing the backup. FAT and exFAT keep an open file's name
    // until then, and the folder could not be removed.
    seabass::infrastructure::rekordbox::forgetArchiveSource(seabass::pathToUtf8(archive));
    fs::remove_all(scratch);
    std::cout << "case 8b (a browsed backup's unanalysed rows read their file's rate out of the archive) OK\n";
}

}  // namespace

// A catalog with damaged entries (#508): the reader leaves out what it
// cannot read and says so. A page that takes the list whole stops with
// what was left out, never gets the short list as if it were whole; a page
// that asks for it gets the tracks and the count, from every stage and
// from the cache as from the read.
void damagedCatalogCases(const std::filesystem::path &fixture)
{
    namespace fs = std::filesystem;
    using seabass::domain::CatalogDamage;
    using seabass::domain::CatalogDamaged;
    const auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
    const auto refusal = [](const std::function<void()> &read) -> std::string {
        try {
            read();
        } catch (const CatalogDamaged &e) {
            return e.what();
        }
        return {};
    };
    {
        std::atomic<int> reads{0};
        LibraryCatalogCache cache(
            [&](Detail stage, const std::string &, const std::string &, std::vector<seabass::domain::Track> &tracks,
                LibraryCatalogCache::StageNotes &notes, seabass::application::ProgressReporter &, CancellationToken) {
                if (stage == Detail::Tracks) {
                    ++reads;
                    tracks = oneTrack("1");
                    notes.damage.tracksLeftOut = 2;
                }
            },
            mtimeFn);
        const std::string expected = "2 tracks in export.pdb could not be read, because their entries are damaged. "
                                     "Export your library from rekordbox again.";
        const std::string said = refusal([&] { (void)cache.tracksFor("rekordbox", "/stick", Detail::Tracks); });
        if (said != expected) {
            std::cerr << "said: " << said << "\n";
            assert(false && "a page taking the list whole stops with what was left out");
        }
        assert(refusal([&] { (void)cache.tracksFor("rekordbox", "/stick"); }) == expected && "at every stage");
        assert(refusal([&] { (void)cache.stagedTracksFor("rekordbox", "/stick", Detail::Full); }) == expected);
        const auto allowed = cache.stagedTracksAllowingDamage("rekordbox", "/stick", Detail::Full);
        assert(allowed.tracks.size() == 1 && allowed.damage.tracksLeftOut == 2 && "asked for, the count comes along");
        const auto again = cache.stagedTracksAllowingDamage("rekordbox", "/stick", Detail::Tracks);
        assert(again.damage.tracksLeftOut == 2 && reads == 1 && "from the cache as from the read");
    }

    {
        // Nobody knows how many are missing (#568): no number is said.
        LibraryCatalogCache cache(
            [&](Detail, const std::string &, const std::string &, std::vector<seabass::domain::Track> &tracks,
                LibraryCatalogCache::StageNotes &notes, seabass::application::ProgressReporter &, CancellationToken) {
                tracks = oneTrack("1");
                notes.damage.tracksUncounted = true;
            },
            mtimeFn);
        assert(refusal([&] { (void)cache.tracksFor("rekordbox", "/stick", Detail::Tracks); })
               == "Some tracks in export.pdb could not be read, because part of its track list is damaged. Export your "
                  "library from rekordbox again.");
        assert(cache.stagedTracksAllowingDamage("rekordbox", "/stick", Detail::Tracks).damage.tracksUncounted);
    }

    // The real stage, on an export.pdb with one track entry whose file path
    // does not read.
    const fs::path root = seabass::testing::scratchRoot() / "library_catalog_cache_test_damaged";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::copy(fixture / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
    const fs::path pdb = root / "PIONEER" / "rekordbox" / "export.pdb";
    {
        seabass::infrastructure::rekordbox::PdbRowWriter writer(seabass::pathToUtf8(pdb));
        seabass::infrastructure::rekordbox::PdbRowWriter::NewTrack t;
        t.pathOnStick = "/Contents/Zzcachepathbroken.mp3";
        t.title = "lost";
        t.date = "2026-12-27";
        (void)writer.addTrack(t);
        assert(writer.commit());
    }
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::string text = "/Contents/Zzcachepathbroken.mp3";
    const std::string named = std::string(1, static_cast<char>((text.size() + 1) * 2 + 1)) + text;
    const auto at = bytes.find(named);
    assert(at != std::string::npos && bytes.find(named, at + 1) == std::string::npos);
    bytes[at] = '\x40';
    bytes[at + 1] = '\x01';
    bytes[at + 2] = '\0';
    {
        std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
    const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");
    LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(), LibraryCatalogCache::realMtimeForTesting());
    const std::string said = refusal([&] { (void)cache.tracksFor("rekordbox", pioneer, Detail::Tracks); });
    if (said != "1 track in export.pdb could not be read, because its entry is damaged. Export your library from "
                "rekordbox again.") {
        std::cerr << "said: " << said << "\n";
        assert(false && "the real stage reads past the entry and the whole list stops with it");
    }
    const auto allowed = cache.stagedTracksAllowingDamage("rekordbox", pioneer, Detail::Full);
    assert(allowed.damage.tracksLeftOut == 1 && !allowed.tracks.empty());
    assert(std::none_of(allowed.tracks.begin(), allowed.tracks.end(),
                        [](const seabass::domain::Track &t) { return t.title == "lost"; }));
    fs::remove_all(root);
    std::cout << "damaged catalog: whole reads stop, a page that asks gets the count OK\n";
}

int main(int argc, char **argv)
{
    // Case 1: a second call for the same (format, path), unchanged mtime,
    // is served from the cache -- the scan function runs exactly once.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        auto a = cache.tracksFor("rekordbox", "/stick");
        auto b = cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 1);
        assert(a.size() == 1 && b.size() == 1);
        assert(a[0].sourceId == "1" && b[0].sourceId == "1");
        std::cout << "case 1 (unchanged mtime -> cache hit, scans once) OK\n";
    }

    // Case 2: a changed mtime forces a re-scan.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack("1");
        };
        std::chrono::system_clock::time_point mtime{};
        auto mtimeFn = [&](const std::string &, const std::string &) { return mtime; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 1);
        mtime += 1s;
        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 2);
        std::cout << "case 2 (changed mtime -> re-scan) OK\n";
    }

    // Case 2b: the MP3 cue timing setting (#50) flipped. An Engine entry
    // was read under the old value, its cues shifted onto rekordbox's
    // timeline or not; served under the new one, a save would move every
    // Engine MP3 cue by the whole offset. So a flip is a miss like a
    // changed mtime, for Engine; rekordbox's rows do not depend on it.
    {
        seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(true);
        struct Restore
        {
            ~Restore() { seabass::domain::MatchingPolicy::reset(); }
        } restore;
        std::map<std::string, int> scans;
        auto scanFn = [&](const std::string &format, const std::string &, seabass::application::ProgressReporter &,
                          CancellationToken) {
            ++scans[format];
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);
        cache.setCountFnForTesting([](const std::string &, const std::string &) { return std::optional<size_t>(1); });

        cache.tracksFor("engine", "/stick/Engine Library", Detail::Cues);
        cache.tracksFor("rekordbox", "/stick", Detail::Cues);
        assert(scans["engine"] == 1 && scans["rekordbox"] == 1);
        assert(cache.plannedUnits("engine", "/stick/Engine Library", Detail::Cues) == 0);

        seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(false);
        const auto planned = cache.plannedUnits("engine", "/stick/Engine Library", Detail::Cues);
        assert(planned.has_value() && *planned > 0 && "a flip plans the Engine read again");
        cache.tracksFor("engine", "/stick/Engine Library", Detail::Tracks);
        assert(scans["engine"] == 2 && "a flip re-reads the Engine catalog");
        cache.tracksFor("engine", "/stick/Engine Library", Detail::Cues);
        assert(scans["engine"] == 2 && "once");
        cache.tracksFor("rekordbox", "/stick", Detail::Cues);
        assert(scans["rekordbox"] == 1 && "rekordbox is not re-read");

        seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(true);
        cache.tracksFor("engine", "/stick/Engine Library", Detail::Cues);
        assert(scans["engine"] == 3 && "and flipped back, read again");
        std::cout << "case 2b (MP3 cue timing flipped -> Engine re-scan) OK\n";
    }

    // Case 2c: the setting is taken once per call and handed to every
    // pass (StageNotes::correctMp3CueTiming), the value the entry is
    // stamped with. Flipped during the Tracks pass, the Cues and Full
    // passes of the same call still read under the old value, and the
    // next call, under the new one, reads again.
    {
        seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(true);
        struct Restore
        {
            ~Restore() { seabass::domain::MatchingPolicy::reset(); }
        } restore;
        std::vector<std::pair<Detail, bool>> seen;
        auto stage = [&](Detail detail, const std::string &, const std::string &,
                         std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                         seabass::application::ProgressReporter &, CancellationToken) {
            seen.emplace_back(detail, notes.correctMp3CueTiming);
            if (detail == Detail::Tracks) {
                tracks = oneTrack("1");
                if (seen.size() == 1) {
                    seabass::domain::MatchingPolicy::setCorrectMp3CueTiming(false);  // Preferences, mid pass
                }
            }
        };
        LibraryCatalogCache cache(stage, fixedMtime());
        cache.tracksFor("engine", "/stick/Engine Library", Detail::Full);
        assert(seen.size() == 3);
        for (const auto &[detail, correct] : seen) {
            assert(correct && "every pass of the call reads under the setting it was stamped with");
        }
        cache.tracksFor("engine", "/stick/Engine Library", Detail::Full);
        assert(seen.size() == 6 && "stamped with the old setting, the entry is read again under the new one");
        for (size_t i = 3; i < seen.size(); ++i) {
            assert(!seen[i].second);
        }
        std::cout << "case 2c (the MP3 cue timing setting is taken once per call, for every pass) OK\n";
    }

    // Case 3: invalidate() forces a re-scan even though mtime hasn't moved.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        cache.tracksFor("rekordbox", "/stick");
        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 1);
        cache.invalidate("rekordbox", "/stick");
        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 2);
        std::cout << "case 3 (invalidate() forces re-scan) OK\n";
    }

    // Case 4: two threads requesting the same uncached key at roughly the
    // same time only trigger one real scan -- the second waits for the
    // first instead of racing it. The scan function sleeps to widen the
    // window in which the race would show up if the "in progress" gating
    // didn't work.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            std::this_thread::sleep_for(100ms);
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        std::atomic<bool> go{false};
        auto worker = [&] {
            while (!go.load()) {
                std::this_thread::yield();
            }
            return cache.tracksFor("rekordbox", "/stick");
        };

        std::vector<seabass::domain::Track> resultA, resultB;
        std::thread t1([&] { resultA = worker(); });
        std::thread t2([&] { resultB = worker(); });
        go = true;
        t1.join();
        t2.join();

        assert(scanCount == 1);
        assert(resultA.size() == 1 && resultB.size() == 1);
        std::cout << "case 4 (concurrent callers for the same key scan once) OK\n";
    }

    // Case 5: different keys (different format, or different path) are
    // cached independently.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &format, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack(format);
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        auto rb = cache.tracksFor("rekordbox", "/stick");
        auto engine = cache.tracksFor("engine", "/stick");
        assert(scanCount == 2);
        assert(rb[0].sourceId == "rekordbox" && engine[0].sourceId == "engine");
        std::cout << "case 5 (different keys cached independently) OK\n";
    }

    // Case 6: invalidate() landing while a scan is already in flight for
    // that key must not be silently undone once that scan completes.
    {
        std::atomic<int> scanCount{0};
        std::atomic<bool> firstScanStarted{false};
        std::atomic<bool> proceedWithFirstScan{false};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            int n = ++scanCount;
            if (n == 1) {
                firstScanStarted = true;
                while (!proceedWithFirstScan.load()) {
                    std::this_thread::yield();
                }
            }
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        std::thread t1([&] { cache.tracksFor("rekordbox", "/stick"); });
        while (!firstScanStarted.load()) {
            std::this_thread::yield();
        }
        // Invalidate while the first scan is still blocked mid-flight,
        // then let it finish.
        cache.invalidate("rekordbox", "/stick");
        proceedWithFirstScan = true;
        t1.join();

        assert(scanCount == 1);
        // A fresh call must re-scan -- the in-flight scan's result must
        // not have been cached despite completing after the invalidate().
        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 2);
        std::cout << "case 6 (invalidate() during an in-flight scan isn't undone by its completion) OK\n";
    }

    // Case 7: invalidateWithOneLibraryMirror() also invalidates
    // "onelibrary" at the same path when format is "rekordbox" (the
    // rekordbox-primary-write-mirrors-into-OneLibrary shape several
    // controllers share), but leaves "onelibrary" alone for any other
    // format -- it's a mirror of rekordbox specifically, not a blanket
    // "also invalidate onelibrary" for every write.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        cache.tracksFor("rekordbox", "/stick");
        cache.tracksFor("onelibrary", "/stick");
        cache.tracksFor("engine", "/stick");
        assert(scanCount == 3);

        cache.invalidateWithOneLibraryMirror("rekordbox", "/stick");
        cache.tracksFor("rekordbox", "/stick");
        cache.tracksFor("onelibrary", "/stick");
        assert(scanCount == 5);  // both rekordbox and its onelibrary mirror re-scanned

        cache.invalidateWithOneLibraryMirror("engine", "/stick");
        cache.tracksFor("engine", "/stick");
        cache.tracksFor("onelibrary", "/stick");
        assert(scanCount == 6);  // engine re-scanned, onelibrary still cached (not a mirror of engine)
        std::cout << "case 7 (invalidateWithOneLibraryMirror only mirrors rekordbox) OK\n";
    }

    // Case 8: a cancelled scan throws OperationCancelled, caches nothing
    // (the next call scans from scratch), and a concurrent waiter on the
    // same key is not handed the cancelled result -- it scans for itself.
    {
        std::atomic<int> scanCount{0};
        std::atomic<bool> firstScanStarted{false};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &,
                          CancellationToken cancel) {
            int n = ++scanCount;
            if (n == 1) {
                firstScanStarted = true;
                while (!cancel.cancelled()) {
                    std::this_thread::yield();
                }
                cancel.throwIfCancelled();
            }
            return oneTrack("complete");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        CancellationToken token;
        bool cancelledSeen = false;
        std::thread t1([&] {
            try {
                cache.tracksFor("rekordbox", "/stick", seabass::application::NullProgressReporter::instance(), token);
            } catch (const OperationCancelled &) {
                cancelledSeen = true;
            }
        });
        while (!firstScanStarted.load()) {
            std::this_thread::yield();
        }
        // A second caller arrives while the first is in flight and waits.
        std::vector<seabass::domain::Track> second;
        std::thread t2([&] { second = cache.tracksFor("rekordbox", "/stick"); });
        std::this_thread::sleep_for(50ms);
        token.cancel();
        t1.join();
        t2.join();

        assert(cancelledSeen);
        assert(scanCount == 2);  // the waiter scanned for itself
        assert(second.size() == 1 && second[0].sourceId == "complete");
        // Cached now, from the complete scan only.
        cache.tracksFor("rekordbox", "/stick");
        assert(scanCount == 2);

        // An already-cancelled token never even starts the scan.
        LibraryCatalogCache fresh(scanFn, mtimeFn);
        CancellationToken dead;
        dead.cancel();
        bool threw = false;
        try {
            fresh.tracksFor("engine", "/stick", seabass::application::NullProgressReporter::instance(), dead);
        } catch (const OperationCancelled &) {
            threw = true;
        }
        assert(threw && scanCount == 2);
        std::cout << "case 8 (a cancelled scan caches nothing and frees its waiters) OK\n";
    }

    // Case 7b: one entry for every spelling of a catalog path. A page hands
    // the native form on Windows, a session derives its sibling with a
    // slash, and a trailing separator is the same place: all of them hit
    // the one cache line, and invalidating under any spelling clears it.
    {
        std::atomic<int> scanCount{0};
        auto scanFn = [&](const std::string &, const std::string &, seabass::application::ProgressReporter &, CancellationToken) {
            scanCount++;
            return oneTrack("1");
        };
        auto mtimeFn = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        LibraryCatalogCache cache(scanFn, mtimeFn);

        cache.tracksFor("rekordbox", "/stick/PIONEER");
        cache.tracksFor("rekordbox", "/stick/PIONEER/");
        cache.tracksFor("rekordbox", "/stick//PIONEER");
        cache.tracksFor("rekordbox", "\\stick\\PIONEER");
        assert(scanCount == 1);
        cache.invalidate("rekordbox", "/stick/PIONEER/");
        cache.tracksFor("rekordbox", "/stick/PIONEER");
        assert(scanCount == 2);
        std::cout << "case 7b (one entry per catalog, whatever the spelling) OK\n";
    }

    stagedCases();
    rememberedCountCases();
    browsedBackupSampleRateCase();
    if (argc > 1) {
        commitInTheLogCases(seabass::pathFromUtf8(argv[1]));
        coversByRekordboxsListCase(seabass::pathFromUtf8(argv[1]));
        heldCatalogCases(seabass::pathFromUtf8(argv[1]));
        lookFailedCase();
        analysisFileFreshnessCases(seabass::pathFromUtf8(argv[1]));
        plannedUnitsMatchThePassesCases(seabass::pathFromUtf8(argv[1]));
        damagedCatalogCases(seabass::pathFromUtf8(argv[1]));
#ifdef SEABASS_TEST_HAVE_PROBE
        engineSampleRateCases(seabass::pathFromUtf8(argv[1]));
        songWithoutLengthCases(seabass::pathFromUtf8(argv[1]));
#else
        std::cout << "SKIP engineSampleRateCases: this build has no metadata probe\n";
#endif
    } else {
        std::cerr << "no fixture given: the analysis-file freshness case did not run; run it with the anonymised library folder as argument (tests/fixtures/anonymized_library), as ctest does\n";
        return 1;
    }

    std::cout << "All library_catalog_cache tests passed.\n";
    return 0;
}
