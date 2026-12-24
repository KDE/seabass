// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #50 at the Engine boundary: a cue on an MP3 is stored on Engine's
// timeline and read on rekordbox's. Through a real scratch Engine library
// and the committed lead-in fixtures (tests/fixtures/mp3-lead-in), with
// the raw sample offsets checked through libdjinterop itself:
//
//   - a cue written at rekordbox time T on a LAME (class D) 44.1 kHz file
//     is stored at (T - 51.18 ms) * 44.1 samples, and reads back as T;
//     both ends of a loop and the main cue too;
//   - Create Engine Library stores the same;
//   - a WAV is not moved;
//   - with the setting off, today's behaviour: stored as T, read as T;
//   - fillCues() moves a row by the difference, never twice;
//   - Create Engine Library converts at the file's own sample rate: a
//     48 kHz MP3's from its frame header, any other file's from the
//     sample-rate source it is given, else 44.1 kHz;
//   - a writer on a scratch copy of the database (FormatWriteSession's)
//     reads the lead-in from the real library's audio, not the copy's.
//   - so does a reader of a copy given the real library as its audio
//     root (a stick backup read beside the live stick).
//   - a row Engine's rekordbox import left unplayed (thirdPartySourceId
//     1) is read as stored; written back, its cues are stored the shift
//     earlier, the mark goes, and they read back the same.
//
// Usage: libdjinterop_engine_mp3_lead_in_test <fixture dir>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "application/use_cases/scan_library.hpp"
#include "domain/matching_policy.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "engine_rates_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::engine;
using seabass::domain::CuePoint;
using seabass::domain::MatchingPolicy;
using seabass::domain::Track;
namespace fs = std::filesystem;

namespace
{

fs::path g_fixtures;

// LAME's 576-sample delay, the 529 FFmpeg adds, and the Info frame
// rekordbox plays: 2257 samples at 44.1 kHz.
constexpr double LameShiftMs = 2257 * 1000.0 / 44100;

bool closeTo(double a, double b, double tolerance = 1e-6)
{
    return std::abs(a - b) < tolerance;
}

// A fresh library holding one track whose file is a copy of `fixture`,
// named song.<extension of the fixture>; `cues` written by Create Engine
// Library itself.
struct Library
{
    fs::path root;
    std::string file;
    EngineLibraryCreationResult created;
};

Library makeLibrary(const std::string &caseName, const std::string &fixture, std::vector<CuePoint> cues = {},
                    EngineLibraryCreator::SampleRateSource sampleRateSource = {})
{
    Library lib;
    lib.root = seabass::testing::scratchRoot() / "seabass_engine_mp3_lead_in_test" / seabass::pathFromUtf8(caseName)
        / "Engine Library";
    fs::remove_all(lib.root.parent_path());
    fs::create_directories(lib.root);
    const fs::path source = g_fixtures / seabass::pathFromUtf8(fixture);
    const fs::path file = lib.root / seabass::pathFromUtf8("song" + seabass::pathToUtf8(source.extension()));
    fs::copy_file(source, file);
    lib.file = seabass::pathToUtf8(file);

    Track t;
    t.sourceId = "r0";
    t.title = "Lead In";
    t.artist = "Artist";
    t.filePath = lib.file;
    t.bpm = 120.0;
    t.durationSeconds = 300.0;
    t.cues = std::move(cues);
    lib.created = EngineLibraryCreator::create(seabass::pathToUtf8(lib.root), {t}, EngineSchemaGeneration::V2, {},
                                               seabass::application::NullProgressReporter::instance(),
                                               seabass::application::CancellationToken::none(), std::nullopt,
                                               std::move(sampleRateSource));
    assert(lib.created.errorMessage.empty() && lib.created.tracksCreated == 1);
    return lib;
}

Track readOne(const Library &lib, LibdjinteropEngineReader *withReader = nullptr)
{
    LibdjinteropEngineReader own(seabass::pathToUtf8(lib.root));
    LibdjinteropEngineReader &reader = withReader ? *withReader : own;
    auto tracks = seabass::application::ScanLibrary(reader).execute();
    assert(tracks.size() == 1);
    return tracks.front();
}

const CuePoint *find(const std::vector<CuePoint> &cues, CuePoint::Kind kind, int pad, bool loop)
{
    for (const auto &c : cues) {
        if (c.kind == kind && c.hotCueNumber == pad && c.isLoop == loop) {
            return &c;
        }
    }
    return nullptr;
}

// What Engine stores, straight from libdjinterop.
struct Raw
{
    double hotCue = -1;
    double loopStart = -1;
    double loopEnd = -1;
    double mainCue = -1;
};

Raw raw(const Library &lib, const std::string &id)
{
    auto db = djinterop::engine::load_database(seabass::pathToUtf8(lib.root));
    auto track = db.track_by_id(std::stoll(id));
    assert(track);
    Raw r;
    const auto hot = track->hot_cues();
    if (hot.size() > 0 && hot[0]) {
        r.hotCue = hot[0]->sample_offset;
    }
    const auto loops = track->loops();
    if (loops.size() > 1 && loops[1]) {
        r.loopStart = loops[1]->start_sample_offset;
        r.loopEnd = loops[1]->end_sample_offset;
    }
    if (const auto main = track->main_cue()) {
        r.mainCue = *main;
    }
    return r;
}

std::vector<CuePoint> theCues()
{
    CuePoint hot{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
    CuePoint loop{CuePoint::Kind::Hot, 2, 10000.0, "#00ff00", "loop"};
    loop.isLoop = true;
    loop.loopEndMs = 14000.0;
    CuePoint memory;
    memory.kind = CuePoint::Kind::Memory;
    memory.positionMs = 8000.0;
    return {hot, loop, memory};
}

void assertReadsBack(const Track &t, double shiftMs)
{
    const CuePoint *hot = find(t.cues, CuePoint::Kind::Hot, 1, false);
    const CuePoint *loop = find(t.cues, CuePoint::Kind::Hot, 2, true);
    const CuePoint *memory = find(t.cues, CuePoint::Kind::Memory, 0, false);
    assert(hot && loop && memory);
    assert(closeTo(hot->positionMs, 5000.0 + shiftMs));
    assert(closeTo(loop->positionMs, 10000.0 + shiftMs));
    assert(closeTo(loop->loopEndMs, 14000.0 + shiftMs));
    assert(closeTo(memory->positionMs, 8000.0 + shiftMs));
}

// `samplesPerMs`: the file's sample rate in kHz, what Engine counts in.
void assertStored(const Raw &r, double shiftMs, double samplesPerMs = 44.1)
{
    assert(closeTo(r.hotCue, (5000.0 - shiftMs) * samplesPerMs, 1e-3));
    assert(closeTo(r.loopStart, (10000.0 - shiftMs) * samplesPerMs, 1e-3));
    assert(closeTo(r.loopEnd, (14000.0 - shiftMs) * samplesPerMs, 1e-3));
    assert(closeTo(r.mainCue, (8000.0 - shiftMs) * samplesPerMs, 1e-3));
}

// A copy of the anonymized fixture's Engine library (schema 3.0.2,
// written by Denon), never the fixture itself. Its rows' files are not
// there: the lead-in comes from lameLeadIn().
struct FixtureCopy
{
    Library lib;
    std::string mdb;
};

FixtureCopy fixtureCopy(const std::string &caseName)
{
    FixtureCopy copy;
    copy.lib.root = seabass::testing::scratchRoot() / "seabass_engine_mp3_lead_in_test" / seabass::pathFromUtf8(caseName)
        / "Engine Library";
    fs::remove_all(copy.lib.root.parent_path());
    fs::create_directories(copy.lib.root.parent_path());
    fs::copy(g_fixtures.parent_path() / "anonymized_library" / "engine", copy.lib.root, fs::copy_options::recursive);
    copy.mdb = seabass::pathToUtf8(copy.lib.root / "Database2" / "m.db");
    return copy;
}

// Every row's MP3 told the LAME fixture's lead-in: 51.18 ms.
LibdjinteropEngineReader::LeadInSource lameLeadIn()
{
    const auto leadIn = seabass::infrastructure::audio::readMp3LeadIn(
        seabass::pathToUtf8(g_fixtures / "lame-cbr-44100.mp3"));
    assert(leadIn);
    return [leadIn](const std::string &) { return leadIn; };
}

// thirdPartySourceId of a 3.x row: 1, or 0 for NULL.
std::int64_t markOf(const std::string &mdb, std::int64_t id)
{
    sqlite3 *db = nullptr;
    sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(db, "SELECT ifnull(thirdPartySourceId, 0) FROM PerformanceData WHERE trackId = ?1", -1, &stmt,
                       nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    std::int64_t mark = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        mark = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return mark;
}

void setMark(const std::string &mdb, std::int64_t id, bool marked)
{
    sqlite3 *db = nullptr;
    sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    const std::string sql = std::string("UPDATE PerformanceData SET thirdPartySourceId = ") + (marked ? "1" : "NULL")
        + " WHERE trackId = " + std::to_string(id);
    const int done = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
    assert(done == SQLITE_OK);
    (void)done;
    sqlite3_close(db);
}

// The row's stored rate as the reader takes it, 44.1 kHz when it has none.
double storedRate(const Library &lib, const std::string &id)
{
    auto db = djinterop::engine::load_database(seabass::pathToUtf8(lib.root));
    const auto rate = db.track_by_id(std::stoll(id))->sample_rate();
    return rate && *rate > 0.0 ? *rate : 44100.0;
}

// Every stored offset of the row: set hot cues, both ends of set loops,
// the main cue when there is one.
std::vector<double> rawAll(const Library &lib, const std::string &id)
{
    auto db = djinterop::engine::load_database(seabass::pathToUtf8(lib.root));
    auto track = db.track_by_id(std::stoll(id));
    std::vector<double> out;
    for (const auto &hot : track->hot_cues()) {
        if (hot && hot->sample_offset >= 0.0) {
            out.push_back(hot->sample_offset);
        }
    }
    for (const auto &loop : track->loops()) {
        if (loop && loop->start_sample_offset >= 0.0 && loop->end_sample_offset >= 0.0) {
            out.push_back(loop->start_sample_offset);
            out.push_back(loop->end_sample_offset);
        }
    }
    if (const auto main = track->main_cue(); main && *main > 0.0) {
        out.push_back(*main);
    }
    return out;
}

// The row's first set hot cue: its pad (1 to 8) and stored offset.
std::pair<int, double> firstHotCue(const Library &lib, const std::string &id)
{
    auto db = djinterop::engine::load_database(seabass::pathToUtf8(lib.root));
    const auto hot = db.track_by_id(std::stoll(id))->hot_cues();
    for (std::size_t i = 0; i < hot.size(); ++i) {
        if (hot[i] && hot[i]->sample_offset >= 0.0) {
            return {static_cast<int>(i) + 1, hot[i]->sample_offset};
        }
    }
    return {0, -1.0};
}

const Track &trackOf(const std::vector<Track> &tracks, std::int64_t id)
{
    const auto found = std::find_if(tracks.begin(), tracks.end(),
                                    [&](const Track &t) { return t.sourceId == std::to_string(id); });
    assert(found != tracks.end());
    return *found;
}

}  // namespace

int main(int argc, char **argv)
{
    assert(argc == 2);
    g_fixtures = seabass::pathFromUtf8(argv[1]);
    MatchingPolicy::reset();
    assert(MatchingPolicy::correctMp3CueTiming());

    // Case 1: the cue writer on a LAME file. 5000 ms on rekordbox's
    // timeline is 5000 - 51.18 ms on Engine's: 220500 - 2257 samples.
    {
        const Library lib = makeLibrary("writer-lame", "lame-cbr-44100.mp3");
        const Track before = readOne(lib);
        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(lib.root));
        writer.writeHotCues(before.sourceId, theCues());

        const Raw r = raw(lib, before.sourceId);
        assert(closeTo(r.hotCue, 220500.0 - 2257.0, 1e-3));
        assertStored(r, LameShiftMs);

        const Track after = readOne(lib);
        assertReadsBack(after, 0.0);
        assert(closeTo(after.cueTimelineShiftMs, LameShiftMs));
        assert(closeTo(after.cueTimelineShiftMs, 51.18, 0.01));

        // Written back as read, nothing moves: read, write, read again.
        LibdjinteropEngineCueWriter again(seabass::pathToUtf8(lib.root));
        again.writeHotCues(after.sourceId, after.cues);
        assertStored(raw(lib, after.sourceId), LameShiftMs);
        assertReadsBack(readOne(lib), 0.0);
        std::cout << "case 1 (writer and reader on a LAME MP3) OK\n";
    }

    // Case 2: Create Engine Library stores the same offsets.
    {
        const Library lib = makeLibrary("creator-lame", "lame-cbr-44100.mp3", theCues());
        const Track t = readOne(lib);
        assertStored(raw(lib, t.sourceId), LameShiftMs);
        assertReadsBack(t, 0.0);
        std::cout << "case 2 (Create Engine Library on a LAME MP3) OK\n";
    }

    // Case 3: a WAV is never moved.
    {
        const Library lib = makeLibrary("writer-wav", "silence.wav");
        // silence.wav is 8 kHz, and a cue goes by its file's rate (#433).
        seabass::testing::writeFileAtRate(seabass::pathFromUtf8(lib.file), 44100);
        const Track before = readOne(lib);
        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(lib.root));
        writer.writeHotCues(before.sourceId, theCues());
        assertStored(raw(lib, before.sourceId), 0.0);
        const Track after = readOne(lib);
        assertReadsBack(after, 0.0);
        assert(after.cueTimelineShiftMs == 0.0);
        std::cout << "case 3 (a WAV is not moved) OK\n";
    }

    // Case 4: the setting off is today's behaviour: stored as given,
    // read as stored. The same row read with it on again is moved.
    {
        MatchingPolicy::setCorrectMp3CueTiming(false);
        const Library lib = makeLibrary("setting-off", "lame-cbr-44100.mp3", theCues());
        const Track t = readOne(lib);
        assertStored(raw(lib, t.sourceId), 0.0);
        assertReadsBack(t, 0.0);
        assert(t.cueTimelineShiftMs == 0.0);

        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(lib.root));
        writer.writeHotCues(t.sourceId, theCues());
        assertStored(raw(lib, t.sourceId), 0.0);

        MatchingPolicy::setCorrectMp3CueTiming(true);
        assertReadsBack(readOne(lib), LameShiftMs);
        std::cout << "case 4 (setting off: positions as stored) OK\n";
    }

    // Case 5: a source that cannot say (a Tracks stage the cache knows
    // nothing for) gives no shift; fillCues() with a source that can
    // moves the row by the whole shift, and a second fillCues() by
    // nothing.
    {
        const Library lib = makeLibrary("fill-cues", "lame-cbr-44100.mp3", theCues());
        LibdjinteropEngineReader blind(seabass::pathToUtf8(lib.root));
        blind.setLeadInSource([](const std::string &) { return std::optional<seabass::domain::Mp3LeadIn>(); });
        std::vector<Track> tracks = blind.readTracks();
        assert(tracks.size() == 1);
        assertReadsBack(tracks.front(), -LameShiftMs);
        assert(tracks.front().cueTimelineShiftMs == 0.0);

        LibdjinteropEngineReader seeing(seabass::pathToUtf8(lib.root));
        int asked = 0;
        seeing.setLeadInSource([&asked](const std::string &file) {
            ++asked;
            return seabass::infrastructure::audio::readMp3LeadIn(file);
        });
        seeing.fillCues(tracks);
        assert(asked == 1);
        assertReadsBack(tracks.front(), 0.0);
        assert(closeTo(tracks.front().cueTimelineShiftMs, LameShiftMs));
        seeing.fillCues(tracks);
        assertReadsBack(tracks.front(), 0.0);
        std::cout << "case 5 (fillCues moves by the difference) OK\n";
    }

    // Case 6: the FFmpeg (Lavc) file: 1105 samples, 25.06 ms.
    {
        const Library lib = makeLibrary("lavc", "ffmpeg-lavc-44100.mp3", theCues());
        const Track t = readOne(lib);
        assertStored(raw(lib, t.sourceId), 1105 * 1000.0 / 44100);
        assertReadsBack(t, 0.0);
        std::cout << "case 6 (an FFmpeg Lavc MP3: 25 ms) OK\n";
    }

    // Case 7: the database behind a scratch copy, as FormatWriteSession
    // puts it for a large save: the copy holds Database2 and no audio, so
    // the row's relative path names no file there. The writer is given
    // the real library as its audio root and still shifts the cues.
    {
        const Library lib = makeLibrary("scratch-copy", "lame-cbr-44100.mp3");
        const Track before = readOne(lib);
        Library scratch;
        scratch.root = lib.root.parent_path() / "scratch" / "Engine Library";
        fs::create_directories(scratch.root);
        fs::copy(lib.root / "Database2", scratch.root / "Database2", fs::copy_options::recursive);
        assert(!fs::exists(scratch.root / "song.mp3"));

        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(scratch.root));
        writer.setAudioRoot(seabass::pathToUtf8(lib.root));
        writer.writeHotCues(before.sourceId, theCues());
        assertStored(raw(scratch, before.sourceId), LameShiftMs);
        std::cout << "case 7 (scratch copy, lead-in from the real library) OK\n";
    }

    // Case 8: a cue inside the lead-in, 30 ms into a LAME file whose
    // shift is 51.18 ms. The hot cue is clamped to Engine's sample 0; the
    // memory cue cannot be (a main cue at 0 is none to Engine), so it is
    // left out, and counted, not lost quietly.
    {
        const Library lib = makeLibrary("inside-lead-in", "lame-cbr-44100.mp3");
        const Track before = readOne(lib);
        CuePoint hot{CuePoint::Kind::Hot, 1, 30.0, "#ff0000", "early"};
        CuePoint memory;
        memory.kind = CuePoint::Kind::Memory;
        memory.positionMs = 30.0;
        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(lib.root));
        writer.writeHotCues(before.sourceId, {hot, memory});
        const Raw r = raw(lib, before.sourceId);
        assert(r.hotCue == 0.0);
        assert(r.mainCue == -1 && "no main cue");
        assert(writer.memoryCuesDroppedByLeadInShift() == 1);

        // One the shift leaves after 0 is kept and not counted.
        memory.positionMs = 60.0;
        writer.writeHotCues(before.sourceId, {hot, memory});
        assert(closeTo(raw(lib, before.sourceId).mainCue, (60.0 - LameShiftMs) * 44.1, 1e-3));
        assert(writer.memoryCuesDroppedByLeadInShift() == 1);
        std::cout << "case 8 (a memory cue inside the lead-in is left out and counted) OK\n";
    }

    // Case 9: the writer's lead-in source is the one answer it uses. A
    // GUI save hands it the stick's checked metadata cache, the reader's
    // answer; here a source says the LAME file is an FFmpeg one (1105
    // samples), and the cues are moved by that, not by the 2257 the
    // file's own start would give.
    {
        const Library lib = makeLibrary("source-honoured", "lame-cbr-44100.mp3");
        const Track before = readOne(lib);
        const auto lavc = seabass::infrastructure::audio::readMp3LeadIn(
            seabass::pathToUtf8(g_fixtures / "ffmpeg-lavc-44100.mp3"));
        assert(lavc && closeTo(seabass::domain::engineToRekordboxOffsetMs(*lavc), 1105 * 1000.0 / 44100));
        int asked = 0;
        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(lib.root));
        writer.setLeadInSource([&](const std::string &file) {
            ++asked;
            assert(file == lib.file);
            return lavc;
        });
        writer.writeHotCues(before.sourceId, theCues());
        assert(asked == 1);
        assertStored(raw(lib, before.sourceId), 1105 * 1000.0 / 44100);
        std::cout << "case 9 (the writer moves cues by its source's lead-in, not the file's) OK\n";
    }

    // Case 10: Create Engine Library picks the main cue by the writer's
    // rule: the earliest memory cue Engine can hold, after the shift. A
    // memory cue 30 ms in (inside the 51.18 ms lead-in) and one at 0:00
    // are left out, not taken as the earliest and clamped to the "no
    // cue" offset 0, and they are not counted as copied.
    {
        CuePoint hot{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
        CuePoint inside;
        inside.kind = CuePoint::Kind::Memory;
        inside.positionMs = 30.0;
        CuePoint atStart = inside;
        atStart.positionMs = 0.0;
        CuePoint later = inside;
        later.positionMs = 8000.0;
        const Library lib = makeLibrary("creator-main-cue", "lame-cbr-44100.mp3", {hot, inside, atStart, later});
        const Raw r = raw(lib, readOne(lib).sourceId);
        assert(closeTo(r.mainCue, (8000.0 - LameShiftMs) * 44.1, 1e-3) && "the cue Engine can hold");
        assert(lib.created.cuesCopied == 2 && "the hot cue and the one main cue");
        assert(lib.created.memoryCuesDroppedByLeadInShift == 1);
        std::cout << "case 10 (Create Engine Library: the main cue by the writer's rule) OK\n";
    }

    // Case 11: a loop the shift starts before Engine's 0. Its start is
    // clamped to 0 and its end stays at the same audio instant, so it
    // keeps its musical end and is that much shorter. A loop wholly
    // inside the lead-in would be [0, 0]: no loop at all (the waveform
    // draws a loop only when its end is after its start), so it is left
    // out and counted, by the writer and by Create Engine Library.
    {
        CuePoint early{CuePoint::Kind::Hot, 2, 30.0, "#00ff00", "early loop"};
        early.isLoop = true;
        early.loopEndMs = 5000.0;
        CuePoint inside{CuePoint::Kind::Hot, 3, 10.0, "#0000ff", "inside"};
        inside.isLoop = true;
        inside.loopEndMs = 40.0;
        auto loopsOf = [](const Library &lib) {
            auto db = djinterop::engine::load_database(seabass::pathToUtf8(lib.root));
            return db.tracks().front().loops();
        };
        const auto check = [&](const Library &lib) {
            const auto loops = loopsOf(lib);
            assert(loops.size() > 2 && loops[1]);
            assert(loops[1]->start_sample_offset == 0.0);
            assert(closeTo(loops[1]->end_sample_offset, (5000.0 - LameShiftMs) * 44.1, 1e-3));
            assert(!loops[2] && "the loop inside the lead-in is left out");
        };

        const Library written = makeLibrary("writer-loops", "lame-cbr-44100.mp3");
        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(written.root));
        writer.writeHotCues(readOne(written).sourceId, {early, inside});
        check(written);
        assert(writer.loopsDroppedByLeadInShift() == 1);
        assert(writer.memoryCuesDroppedByLeadInShift() == 0);

        const Library created = makeLibrary("creator-loops", "lame-cbr-44100.mp3", {early, inside});
        check(created);
        assert(created.created.cuesCopied == 1);
        assert(created.created.loopsDroppedByLeadInShift == 1);
        std::cout << "case 11 (a loop the shift starts before 0: clamped, or left out when empty) OK\n";
    }

    // Case 12: reading a copy of a library (a stick backup, a scratch
    // copy) finds no audio beside it, so the lead-in reads as nothing and
    // the cues would come back on Engine's timeline, next to the live
    // stick's shifted ones. With the real library as its audio root the
    // reader shifts them as it does on the stick.
    {
        const Library lib = makeLibrary("reader-copy", "lame-cbr-44100.mp3", theCues());
        const fs::path copy = lib.root.parent_path() / "backup" / "Engine Library";
        fs::create_directories(copy);
        fs::copy(lib.root / "Database2", copy / "Database2", fs::copy_options::recursive);
        assert(!fs::exists(copy / "song.mp3"));

        LibdjinteropEngineReader unrooted(seabass::pathToUtf8(copy));
        const Track alone = seabass::application::ScanLibrary(unrooted).execute().front();
        assert(alone.cueTimelineShiftMs == 0.0 && "no audio beside the copy: Engine's own timeline");

        LibdjinteropEngineReader reader(seabass::pathToUtf8(copy));
        reader.setAudioRoot(seabass::pathToUtf8(lib.root));
        const Track t = seabass::application::ScanLibrary(reader).execute().front();
        assert(closeTo(t.cueTimelineShiftMs, LameShiftMs) && "the copy's cues are shifted by the real file's lead-in");
        assertReadsBack(t, 0.0);
        assert(t.filePath == seabass::pathToUtf8((copy / "song.mp3").lexically_normal())
               && "the row's path still names the library that was read");

        // fillCues() resolves through the same root.
        Track filled = alone;
        LibdjinteropEngineReader again(seabass::pathToUtf8(copy));
        again.setAudioRoot(seabass::pathToUtf8(lib.root));
        std::vector<Track> rows = {filled};
        again.fillCues(rows);
        assert(closeTo(rows.front().cueTimelineShiftMs, LameShiftMs));
        assertReadsBack(rows.front(), 0.0);
        std::cout << "case 12 (a copy of the library, lead-in from the real library's audio) OK\n";
    }

    // Case 13: the correction setting is taken once per pass. Flipped by
    // Preferences halfway through a read (here: by the lead-in source,
    // on its first answer), every row is still read under the value the
    // pass started with, never a mix of shifted and unshifted rows the
    // catalog cache would stamp with one setting.
    {
        const fs::path root = seabass::testing::scratchRoot() / "seabass_engine_mp3_lead_in_test" / "policy-pass"
            / "Engine Library";
        fs::remove_all(root.parent_path());
        fs::create_directories(root);
        std::vector<Track> rows;
        for (const std::string name : {"one.mp3", "two.mp3", "three.mp3"}) {
            fs::copy_file(g_fixtures / "lame-cbr-44100.mp3", root / seabass::pathFromUtf8(name));
            Track t;
            t.sourceId = "r" + name;
            t.title = name;
            t.artist = "Artist";
            t.filePath = seabass::pathToUtf8(root / seabass::pathFromUtf8(name));
            t.bpm = 120.0;
            t.durationSeconds = 300.0;
            t.cues = theCues();
            rows.push_back(t);
        }
        const auto created = EngineLibraryCreator::create(seabass::pathToUtf8(root), rows, EngineSchemaGeneration::V2, {});
        assert(created.errorMessage.empty() && created.tracksCreated == 3);

        const auto flippingSource = [](bool to) {
            return [to, flipped = false](const std::string &file) mutable {
                if (!flipped) {
                    MatchingPolicy::setCorrectMp3CueTiming(to);
                    flipped = true;
                }
                return seabass::infrastructure::audio::readMp3LeadIn(file);
            };
        };

        MatchingPolicy::setCorrectMp3CueTiming(true);
        LibdjinteropEngineReader reader(seabass::pathToUtf8(root));
        reader.setLeadInSource(flippingSource(false));
        auto tracks = seabass::application::ScanLibrary(reader).execute();
        assert(tracks.size() == 3);
        for (const Track &t : tracks) {
            assert(closeTo(t.cueTimelineShiftMs, LameShiftMs) && "every row read under the setting the pass began with");
            assertReadsBack(t, 0.0);
        }
        assert(reader.correctsMp3CueTiming() && "the reader says which setting its last pass used");

        // fillCues() captures too: the setting off when it starts, and
        // flipped on by its first answer, takes every row back to
        // Engine's timeline.
        reader.setLeadInSource(flippingSource(true));
        MatchingPolicy::setCorrectMp3CueTiming(false);
        reader.fillCues(tracks);
        for (const Track &t : tracks) {
            assert(t.cueTimelineShiftMs == 0.0 && "fillCues() reads under the setting it began with");
            assertReadsBack(t, -LameShiftMs);
        }
        assert(!reader.correctsMp3CueTiming());

        // A caller that took the setting itself (the catalog cache, which
        // stamps its entry with it) hands it in, and the policy is not
        // asked at all.
        MatchingPolicy::setCorrectMp3CueTiming(false);
        LibdjinteropEngineReader handed(seabass::pathToUtf8(root));
        handed.setCorrectMp3CueTiming(true);
        for (const Track &t : seabass::application::ScanLibrary(handed).execute()) {
            assert(closeTo(t.cueTimelineShiftMs, LameShiftMs) && "the setting handed in, not the policy's");
        }
        MatchingPolicy::reset();
        std::cout << "case 13 (the correction setting is taken once per pass) OK\n";
    }

    // Case 14: fillCues() asks the lead-in of every cued MP3 row, a file
    // read each over USB, so it ticks a row at a time, one stretch the
    // length of the rows (what the catalog cache plans for its Cues
    // stage), with the correction on or off.
    {
        struct Recording : seabass::application::ProgressReporter
        {
            std::vector<std::pair<std::string, size_t>> starts;
            std::vector<size_t> ticks;
            int finishes = 0;
            void start(const std::string &label, size_t total) override { starts.emplace_back(label, total); }
            void tick(size_t current) override { ticks.push_back(current); }
            void finish() override { ++finishes; }
            void warn(const std::string &) override {}
        };
        const Library lib = makeLibrary("fill-progress", "lame-cbr-44100.mp3", theCues());
        Track bare = readOne(lib);
        bare.cues.clear();  // a row with no cues is ticked too
        for (const bool correct : {true, false}) {
            MatchingPolicy::setCorrectMp3CueTiming(correct);
            std::vector<Track> rows = {readOne(lib), bare, readOne(lib)};
            Recording recording;
            LibdjinteropEngineReader reader(seabass::pathToUtf8(lib.root));
            reader.setProgressReporter(recording);
            reader.fillCues(rows);
            assert(recording.starts.size() == 1 && recording.starts.front().second == rows.size());
            assert((recording.ticks == std::vector<size_t>{1, 2, 3}) && "a tick per row");
            assert(recording.finishes == 1);
        }
        MatchingPolicy::reset();
        std::cout << "case 14 (fillCues() ticks a row at a time) OK\n";
    }

    // Case 15: Create Engine Library on a 48 kHz MP3. Engine counts a
    // cue in the file's own samples; converted at 44.1 kHz every cue
    // landed 8 % early on a Prime 4. The rate comes from the MP3's frame
    // header, with no sample-rate source given at all. Read back through
    // a reader that knows the file's rate: without one the reader falls
    // back to 44.1 kHz too and would agree with a wrong stored value.
    {
        const auto leadIn = seabass::infrastructure::audio::readMp3LeadIn(
            seabass::pathToUtf8(g_fixtures / "lame-cbr-48000.mp3"));
        assert(leadIn && leadIn->sampleRate == 48000);
        const double shift48 = seabass::domain::engineToRekordboxOffsetMs(*leadIn);
        assert(closeTo(shift48, 2257 * 1000.0 / 48000, 0.01));

        const Library lib = makeLibrary("creator-48k", "lame-cbr-48000.mp3", theCues());
        const Raw r = raw(lib, readOne(lib).sourceId);
        std::cout << "case 15: hot cue stored at " << r.hotCue << " samples, expected "
                  << (5000.0 - shift48) * 48.0 << "\n";
        assertStored(r, shift48, 48.0);

        LibdjinteropEngineReader reader(seabass::pathToUtf8(lib.root));
        reader.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        assertReadsBack(readOne(lib, &reader), 0.0);

        // The rate matters with the correction off too: stored unshifted,
        // still at 48 kHz.
        MatchingPolicy::setCorrectMp3CueTiming(false);
        const Library off = makeLibrary("creator-48k-off", "lame-cbr-48000.mp3", theCues());
        assertStored(raw(off, readOne(off).sourceId), 0.0, 48.0);
        MatchingPolicy::reset();
        std::cout << "case 15 (Create Engine Library on a 48 kHz MP3: its own rate) OK\n";
    }

    // Case 16: a file that is not an MP3 takes its rate from the source
    // Create Engine Library is handed: silence.wav is 8 kHz, so a hot cue
    // at 50 ms is sample 400, not 2205. When the source cannot say, the
    // start of the file does (#433).
    {
        const CuePoint hot{CuePoint::Kind::Hot, 1, 50.0, "#ff0000", "early"};
        std::vector<std::string> asked;
        const Library lib = makeLibrary("creator-wav-8k", "silence.wav", {hot}, [&asked](const std::string &file) {
            asked.push_back(file);
            return std::optional<double>(8000.0);
        });
        const Raw r = raw(lib, readOne(lib).sourceId);
        std::cout << "case 16: hot cue stored at " << r.hotCue << " samples, expected 400\n";
        assert(closeTo(r.hotCue, 400.0, 1e-6));
        assert(asked.size() == 1 && asked.front() == lib.file);

        const Library blind = makeLibrary("creator-wav-unknown", "silence.wav", {hot},
                                          [](const std::string &) { return std::optional<double>(); });
        assert(closeTo(raw(blind, readOne(blind).sourceId).hotCue, 400.0, 1e-6));
        std::cout << "case 16 (Create Engine Library: a WAV at the source's rate, else at its header's) OK\n";
    }

    // Case 17: a row Engine's rekordbox import made and no player has
    // loaded (thirdPartySourceId = 1) holds its cues on rekordbox's
    // timeline already: read as stored, cueTimelineShiftMs 0, by
    // readTracks() and by fillCues() alike. The same row with the mark
    // taken off reads moved by the file's shift. A copy of the anonymized
    // fixture (schema 3.0.2, its MP3s told a LAME lead-in), row 69: an
    // analysed MP3 with hot cues, marked.
    {
        const FixtureCopy copy = fixtureCopy("marked-read");
        const std::int64_t id = 69;
        const auto [pad, storedOffset] = firstHotCue(copy.lib, std::to_string(id));
        const double rate = storedRate(copy.lib, std::to_string(id));
        assert(pad > 0 && rate > 0.0);
        assert(markOf(copy.mdb, id) == 1);
        const double storedMs = storedOffset / rate * 1000.0;

        LibdjinteropEngineReader reader(seabass::pathToUtf8(copy.lib.root));
        reader.setLeadInSource(lameLeadIn());
        const Track marked = trackOf(reader.readTracks(), id);
        const CuePoint *hot = find(marked.cues, CuePoint::Kind::Hot, pad, false);
        assert(hot);
        std::cout << "case 17: marked row's hot cue " << pad << " read at " << hot->positionMs << " ms, stored "
                  << storedMs << " ms\n";
        assert(closeTo(hot->positionMs, storedMs, 1e-6));
        assert(marked.cueTimelineShiftMs == 0.0);
        assert(marked.engineCuesOnRekordboxTimeline);
        // The writer still takes the file's shift off: the planners' shift.
        assert(closeTo(marked.engineCueWriteShiftMs, LameShiftMs));
        // Only rows with cues say so.
        const Track uncued = trackOf(reader.readTracks(), 1);
        assert(uncued.cues.empty() && !uncued.engineCuesOnRekordboxTimeline);

        // fillCues() on what a reader with no lead-in read (the catalog
        // cache's Tracks stage), by a reader of its own (its Cues stage):
        // still as stored.
        LibdjinteropEngineReader blind(seabass::pathToUtf8(copy.lib.root));
        blind.setLeadInSource([](const std::string &) { return std::optional<seabass::domain::Mp3LeadIn>(); });
        std::vector<Track> tracks = blind.readTracks();
        LibdjinteropEngineReader seeing(seabass::pathToUtf8(copy.lib.root));
        seeing.setLeadInSource(lameLeadIn());
        seeing.fillCues(tracks);
        const Track filled = trackOf(tracks, id);
        assert(closeTo(find(filled.cues, CuePoint::Kind::Hot, pad, false)->positionMs, storedMs, 1e-6));
        assert(filled.cueTimelineShiftMs == 0.0);
        assert(filled.engineCuesOnRekordboxTimeline);

        setMark(copy.mdb, id, false);
        const Track unmarked = trackOf(reader.readTracks(), id);
        std::cout << "case 17: unmarked, read at " << find(unmarked.cues, CuePoint::Kind::Hot, pad, false)->positionMs
                  << " ms\n";
        assert(closeTo(find(unmarked.cues, CuePoint::Kind::Hot, pad, false)->positionMs, storedMs + LameShiftMs, 1e-6));
        assert(closeTo(unmarked.cueTimelineShiftMs, LameShiftMs));
        assert(!unmarked.engineCuesOnRekordboxTimeline);
        // fillCues() over what was read while the row was marked: the mark
        // goes with the positions read, so a row whose cues fillCues() does
        // not read again keeps the flag and its positions, whatever the
        // mark says now.
        LibdjinteropEngineReader later(seabass::pathToUtf8(copy.lib.root));
        later.setLeadInSource(lameLeadIn());
        later.fillCues(tracks);
        const Track refilled = trackOf(tracks, id);
        assert(closeTo(find(refilled.cues, CuePoint::Kind::Hot, pad, false)->positionMs, storedMs, 1e-6));
        assert(refilled.engineCuesOnRekordboxTimeline && refilled.cueTimelineShiftMs == 0.0);
        assert(closeTo(refilled.engineCueWriteShiftMs, LameShiftMs) && closeTo(filled.engineCueWriteShiftMs, LameShiftMs));

        // A row whose cues fillCues() does read again (row 17 records no
        // sample rate, so a sample rate source has them read at the
        // file's) takes the mark as it is then.
        const std::int64_t unrated = 17;
        const auto [unratedPad, unratedOffset] = firstHotCue(copy.lib, std::to_string(unrated));
        assert(unratedPad > 0 && markOf(copy.mdb, unrated) == 1);
        std::vector<Track> again = reader.readTracks();
        assert(trackOf(again, unrated).engineCuesOnRekordboxTimeline);
        setMark(copy.mdb, unrated, false);
        // Row 73, also marked and without a stored rate, loses its cues
        // before they are read again (a writer whose shift is not known
        // leaves its mark): read again with none, it carries neither the
        // flag nor a shift, as no row without cues does.
        const std::int64_t emptied = 73;
        assert(markOf(copy.mdb, emptied) == 1);
        assert(trackOf(again, emptied).engineCuesOnRekordboxTimeline
               && closeTo(trackOf(again, emptied).engineCueWriteShiftMs, LameShiftMs));
        {
            LibdjinteropEngineCueWriter clearing(seabass::pathToUtf8(copy.lib.root));
            clearing.setLeadInSource([](const std::string &) { return std::optional<seabass::domain::Mp3LeadIn>(); });
            clearing.writeHotCues(std::to_string(emptied), {});
        }
        LibdjinteropEngineReader rated(seabass::pathToUtf8(copy.lib.root));
        rated.setLeadInSource(lameLeadIn());
        rated.setSampleRateSource([](const std::string &) { return std::optional<double>(44100.0); });
        rated.fillCues(again);
        const Track reRead = trackOf(again, unrated);
        std::cout << "case 17: re-read row's hot cue " << unratedPad << " at "
                  << find(reRead.cues, CuePoint::Kind::Hot, unratedPad, false)->positionMs << " ms\n";
        assert(!reRead.engineCuesOnRekordboxTimeline && "the mark as it is now");
        assert(closeTo(find(reRead.cues, CuePoint::Kind::Hot, unratedPad, false)->positionMs,
                    unratedOffset / 44100.0 * 1000.0 + LameShiftMs, 1e-6));
        const Track emptiedRow = trackOf(again, emptied);
        assert(emptiedRow.cues.empty() && markOf(copy.mdb, emptied) == 1);
        assert(!emptiedRow.engineCuesOnRekordboxTimeline && emptiedRow.cueTimelineShiftMs == 0.0
               && emptiedRow.engineCueWriteShiftMs == 0.0 && "no flag and no shift on a row without cues");
        std::cout << "case 17 (a marked row's cues are read as stored, an unmarked row's moved) OK\n";
    }

    // Case 18: round trip on a marked row. Read (as stored), written back
    // as read (writeHotCues takes the file's shift off and the mark with
    // it), read again: the same positions to within a sample, stored that
    // shift earlier, and no mark. Row 618 of the fixture: a hot cue and a
    // loop, marked.
    {
        const FixtureCopy copy = fixtureCopy("marked-round-trip");
        seabass::testing::giveRowsASampleRate(copy.lib.root);
        const std::int64_t id = 618;
        const std::string sourceId = std::to_string(id);
        assert(markOf(copy.mdb, id) == 1);
        const double rate = storedRate(copy.lib, sourceId);
        const auto storedBefore = rawAll(copy.lib, sourceId);
        assert(!storedBefore.empty());

        LibdjinteropEngineReader reader(seabass::pathToUtf8(copy.lib.root));
        reader.setLeadInSource(lameLeadIn());
        const Track before = trackOf(reader.readTracks(), id);
        assert(before.cueTimelineShiftMs == 0.0);
        assert(std::any_of(before.cues.begin(), before.cues.end(), [](const CuePoint &c) { return c.isLoop; }));

        LibdjinteropEngineCueWriter writer(seabass::pathToUtf8(copy.lib.root));
        writer.setLeadInSource(lameLeadIn());
        writer.writeHotCues(sourceId, before.cues);
        assert(markOf(copy.mdb, id) == 0);

        const auto storedAfter = rawAll(copy.lib, sourceId);
        assert(storedAfter.size() == storedBefore.size());
        const double shiftSamples = LameShiftMs / 1000.0 * rate;
        for (std::size_t i = 0; i < storedBefore.size(); ++i) {
            std::cout << "case 18: stored " << storedBefore[i] << " -> " << storedAfter[i] << " samples\n";
            assert(closeTo(storedAfter[i], storedBefore[i] - shiftSamples, 1e-3));
        }

        const Track after = trackOf(reader.readTracks(), id);
        assert(closeTo(after.cueTimelineShiftMs, LameShiftMs));
        assert(after.cues.size() == before.cues.size());
        const double oneSampleMs = 1000.0 / rate;
        for (const CuePoint &cue : before.cues) {
            const CuePoint *again = find(after.cues, cue.kind, cue.hotCueNumber, cue.isLoop);
            assert(again);
            assert(closeTo(again->positionMs, cue.positionMs, oneSampleMs));
            if (cue.isLoop) {
                assert(closeTo(again->loopEndMs, cue.loopEndMs, oneSampleMs));
            }
        }
        std::cout << "case 18 (a marked row read, written back, read again) OK\n";
    }

    // Case 19: the marks cannot be read. Without them a row's cues would
    // read on the wrong timeline, and a write would put them back that
    // way: the pass fails rather than read on. fillCues() reads the marks
    // only for rows whose cues it reads again, so a pass that reads none
    // again opens nothing and does not fail; one that does, fails. The
    // copy's m.db is replaced by bytes that are not a database: before
    // fillCues() for the first, while it reads (at its second sample rate
    // asked, after a first row's cues are read again) for the second.
    {
        const FixtureCopy copy = fixtureCopy("marks-unreadable");
        LibdjinteropEngineReader reader(seabass::pathToUtf8(copy.lib.root));
        reader.setLeadInSource(lameLeadIn());
        std::vector<Track> tracks = reader.readTracks();
        const auto damage = [&] {
            std::ofstream damaged(seabass::pathFromUtf8(copy.mdb), std::ios::binary | std::ios::trunc);
            damaged << std::string(4096, 'x');
        };

        // Nothing to read again: only the rows that record a sample rate,
        // with a sample rate source as the catalog cache's Cues stage
        // has. fillRatesFromSource() cannot open the damaged database,
        // says so once and reads nothing again; no mark is read, and the
        // pass does not fail.
        const FixtureCopy quietCopy = fixtureCopy("marks-unread");
        std::vector<Track> quietTracks;
        for (const Track &t : tracks) {
            if (!t.cueRateUnverified) {
                quietTracks.push_back(t);
            }
        }
        assert(!quietTracks.empty());
        {
            std::ofstream damaged(seabass::pathFromUtf8(quietCopy.mdb), std::ios::binary | std::ios::trunc);
            damaged << std::string(4096, 'x');
        }
        struct Warnings : seabass::application::ProgressReporter
        {
            std::vector<std::string> said;
            void start(const std::string &, size_t) override {}
            void tick(size_t) override {}
            void finish() override {}
            void warn(const std::string &message) override { said.push_back(message); }
        };
        Warnings warnings;
        LibdjinteropEngineReader quiet(seabass::pathToUtf8(quietCopy.lib.root));
        quiet.setProgressReporter(warnings);
        quiet.setLeadInSource(lameLeadIn());
        int quietAsked = 0;
        quiet.setSampleRateSource([&](const std::string &) {
            ++quietAsked;
            return std::optional<double>(44100.0);
        });
        quiet.fillCues(quietTracks);  // throws if it read the marks
        for (const auto &w : warnings.said) {
            std::cout << "case 19: warned: " << w << "\n";
        }
        assert(quietAsked == 0);
        assert(warnings.said.size() == 1
               && warnings.said.front().rfind("the sample rates of unanalysed tracks were not looked up: ", 0) == 0);
        std::cout << "case 19: a pass that reads no cues again reads no mark\n";

        LibdjinteropEngineReader later(seabass::pathToUtf8(copy.lib.root));
        later.setLeadInSource(lameLeadIn());
        int asked = 0;
        later.setSampleRateSource([&](const std::string &) {
            if (++asked == 2) {
                damage();
            }
            return std::optional<double>(44100.0);
        });
        bool failed = false;
        try {
            later.fillCues(tracks);
        } catch (const std::exception &e) {
            failed = true;
            std::cout << "case 19: fillCues failed: " << e.what() << "\n";
        }
        assert(asked >= 2);
        assert(failed && "the pass fails when the marks cannot be read");
        std::cout << "case 19 (marks that cannot be read fail the pass that needs them) OK\n";
    }

    MatchingPolicy::reset();
    fs::remove_all(seabass::testing::scratchRoot() / "seabass_engine_mp3_lead_in_test");
    std::cout << "all libdjinterop_engine_mp3_lead_in_test cases passed\n";
    return 0;
}
