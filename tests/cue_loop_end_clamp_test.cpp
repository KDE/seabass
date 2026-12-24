// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #51: compared Seabass's cue round-trip rules with dj-data-converter's
// conventions. Adopted its clamping rule: a loop whose end lies before its
// start is read with the end clamped to the start, in every reader (rekordbox
// ANLZ's PCO2 and legacy PCOB lists, OneLibrary's cue table, Engine, and the
// local metadata store), so a turned-round loop reads the same wherever it
// came from and a sync sees no difference between two sticks holding it.
//
// Deliberately not adopted: writing a memory cue beside every hot cue tagged
// "[djdc]" (every format Seabass syncs between has real hot and memory slots,
// so a duplicate copy is clutter, and the way back is matched by position,
// not by a name tag), and dropping a memory cue that sits at a hot cue's
// position (both slots are real in every format we write; the Engine
// translation already gives such a memory cue no second pad).

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/scan_library.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/track.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "engine_rates_fixture.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::domain;
using namespace seabass::infrastructure;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;

namespace
{

int failures = 0;
int reported = 0;

// "case ... OK" only when the case added no failure since the last one.
void caseDone(const std::string &what)
{
    std::cout << "case " << what << (failures == reported ? " OK\n" : " FAILED\n");
    reported = failures;
}

void require(bool condition, const std::string &what)
{
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

const std::string AnalyzePath = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";

// Wraps sections in a minimal ANLZ file: the 12-byte PMAI header plus the
// sections, the shape anlz_file_test's buildMinimalAnlz() uses.
std::string anlzFile(const std::vector<std::string> &sections)
{
    std::string data = "PMAI";
    rekordbox::appendU32BE(data, 12);  // len_header
    rekordbox::appendU32BE(data, 0);   // len_file, patched below
    for (const auto &section : sections) {
        data += section;
    }
    rekordbox::writeU32BE(data, 8, static_cast<uint32_t>(data.size()));
    return data;
}

// Serves the analysis files of one track from memory, keyed the way
// AnlzByteSource is: relative to the PIONEER folder.
class MapSource : public rekordbox::AnlzByteSource
{
public:
    std::map<std::string, std::string> files;
    std::optional<std::string> read(const std::string &relativePath, bool *damaged = nullptr) override
    {
        const auto found = files.find(relativePath);
        return found == files.end() ? std::nullopt : std::optional<std::string>(found->second);
    }
};

const CuePoint *findHot(const std::vector<CuePoint> &cues, int pad)
{
    for (const auto &c : cues) {
        if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad) {
            return &c;
        }
    }
    return nullptr;
}

const CuePoint *findMemoryLoop(const std::vector<CuePoint> &cues)
{
    for (const auto &c : cues) {
        if (c.kind == CuePoint::Kind::Memory && c.isLoop) {
            return &c;
        }
    }
    return nullptr;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_cue_loop_end_clamp_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // 1. rekordbox ANLZ, modern PCO2 hot list: a turned-round hot loop
    // (loop-out before loop-in) reads with its end clamped to its start,
    // and a normal loop is left exactly as it is.
    {
        rekordbox::RawHotCueEntry turnedRound;
        turnedRound.hotCueNumber = 1;
        turnedRound.timeMs = 10000;
        turnedRound.isLoop = true;
        turnedRound.loopEndMs = 5000;  // before the start: the damage
        rekordbox::RawHotCueEntry normal;
        normal.hotCueNumber = 2;
        normal.timeMs = 20000;
        normal.isLoop = true;
        normal.loopEndMs = 24000;

        MapSource source;
        source.files["USBANLZ/P001/00000001/ANLZ0000.EXT"] = anlzFile(
            {rekordbox::AnlzCueCodec::encodeHotCues({turnedRound, normal}, rekordbox::CueListTypeHot)});
        const auto cues = rekordbox::readAnalysisFileCues(source, AnalyzePath);
        require(cues && cues->size() == 2, "the PCO2 hot list reads as two hot cues");
        if (cues && cues->size() == 2) {
            const CuePoint *pad1 = findHot(*cues, 1);
            const CuePoint *pad2 = findHot(*cues, 2);
            require(pad1 && pad1->isLoop, "pad 1 reads as a loop");
            require(pad1 && pad1->positionMs == 10000.0, "pad 1 starts at 10000 ms");
            require(pad1 && pad1->loopEndMs == 10000.0,
                    "pad 1's end is clamped to its start (read " + std::to_string(pad1 ? pad1->loopEndMs : -1.0)
                        + ", wanted 10000)");
            require(pad2 && pad2->isLoop && pad2->loopEndMs == 24000.0,
                    "a normal loop keeps its end (read " + std::to_string(pad2 ? pad2->loopEndMs : -1.0)
                        + ", wanted 24000)");
        }
        caseDone("1 (PCO2 hot loop with end before start reads clamped; normal loop untouched)");
    }

    // 2. rekordbox ANLZ, modern PCO2 memory list and the legacy PCOB list in
    // the .DAT: the same clamping there.
    {
        rekordbox::RawHotCueEntry memoryTurnedRound;
        memoryTurnedRound.hotCueNumber = 0;
        memoryTurnedRound.timeMs = 30000;
        memoryTurnedRound.isLoop = true;
        memoryTurnedRound.loopEndMs = 25000;

        rekordbox::LegacyCueEntry legacyTurnedRound;
        legacyTurnedRound.hotCueNumber = 0;
        legacyTurnedRound.timeMs = 40000;
        legacyTurnedRound.isLoop = true;
        legacyTurnedRound.loopEndMs = 35000;

        MapSource source;
        source.files["USBANLZ/P001/00000001/ANLZ0000.EXT"] = anlzFile(
            {rekordbox::AnlzCueCodec::encodeHotCues({memoryTurnedRound}, rekordbox::CueListTypeMemory)});
        source.files["USBANLZ/P001/00000001/ANLZ0000.DAT"] = anlzFile(
            {rekordbox::AnlzLegacyCueCodec::encodeCues({legacyTurnedRound}, rekordbox::CueListTypeMemory)});
        const auto cues = rekordbox::readAnalysisFileCues(source, AnalyzePath);
        require(cues && cues->size() == 2, "the memory lists read as two memory loops");
        if (cues) {
            for (const CuePoint &cue : *cues) {
                require(cue.kind == CuePoint::Kind::Memory && cue.isLoop, "a memory-list entry reads as a memory loop");
                require(cue.loopEndMs == cue.positionMs,
                        "a legacy or memory loop's end is clamped to its start (position "
                            + std::to_string(cue.positionMs) + ", end read " + std::to_string(cue.loopEndMs) + ")");
            }
        }
        caseDone("2 (PCO2 memory list and legacy PCOB list clamp a turned-round loop)");
    }

    // 3. OneLibrary's cue table: a row flagged as an active loop whose
    // out point lies before its in point reads with the out point clamped
    // to the in point; a normal loop row keeps its out point.
    {
        const fs::path pioneer = root / "onelibrary";
        fs::create_directories(pioneer / "rekordbox");
        const std::string dbPath = onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        {
            onelibrary::SqlCipherLibrary lib;
            onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar);");
            db.exec(
                "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                "outUsec integer);");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'T', '/Contents/t.mp3');");
            // kind 1 = hot cue pad 1; the loop's out (5 s) is before its in (10 s).
            db.exec(
                "INSERT INTO cue (cue_id, content_id, kind, isActiveLoop, inUsec, outUsec) VALUES "
                "(1, 1, 1, 1, 10000000, 5000000);");
            // kind 0 = memory cue; a normal loop, out after in.
            db.exec(
                "INSERT INTO cue (cue_id, content_id, kind, isActiveLoop, inUsec, outUsec) VALUES "
                "(2, 1, 0, 1, 20000000, 24000000);");
        }
        onelibrary::SqlCipherLibrary lib;
        onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
        db.exec(onelibrary::oneLibraryKeyPragma(dbPath));
        const auto table = onelibrary::readCueTable(db, 1);
        require(table.size() == 2, "the cue table reads as two entries");
        for (const auto &entry : table) {
            require(entry.understood() && entry.cue.isLoop, "each row reads as a loop");
            if (entry.cue.kind == CuePoint::Kind::Hot) {
                require(entry.cue.positionMs == 10000.0 && entry.cue.loopEndMs == 10000.0,
                        "the hot loop's out is clamped to its in (end read "
                            + std::to_string(entry.cue.loopEndMs) + ", wanted 10000)");
            } else {
                require(entry.cue.positionMs == 20000.0 && entry.cue.loopEndMs == 24000.0,
                        "a normal memory loop keeps its out (end read " + std::to_string(entry.cue.loopEndMs)
                            + ", wanted 24000)");
            }
        }
        caseDone("3 (OneLibrary cue table clamps a loop row whose out is before its in)");
    }

    // 4. Engine: a stored loop whose end sample offset lies before its start
    // one reads with the end clamped to the start; a normal loop is
    // untouched.
    {
        const fs::path engineRoot = root / "engine" / "Engine Library";
        fs::create_directories(engineRoot.parent_path());
        Track t;
        t.sourceId = "r0";
        t.title = "Loop Song";
        t.artist = "Artist";
        t.filePath = pathToUtf8(engineRoot / "song.mp3");
        t.bpm = 128.0;
        t.durationSeconds = 300.0;
        const auto created = engine::EngineLibraryCreator::create(pathToUtf8(engineRoot), {t},
                                                                   engine::EngineSchemaGeneration::V2, {});
        require(created.errorMessage.empty() && created.tracksCreated == 1, "the Engine library is created");

        engine::LibdjinteropEngineReader reader(pathToUtf8(engineRoot));
        const auto tracks = seabass::application::ScanLibrary(reader).execute();
        require(tracks.size() == 1, "the Engine library reads as one track");
        const std::string sourceId = tracks.empty() ? std::string() : tracks.front().sourceId;

        CuePoint turnedRound{CuePoint::Kind::Hot, 2, 10000.0, "#00ff00", "turned round"};
        turnedRound.isLoop = true;
        turnedRound.loopEndMs = 5000.0;
        CuePoint normal{CuePoint::Kind::Hot, 3, 20000.0, "#ff0000", "normal"};
        normal.isLoop = true;
        normal.loopEndMs = 24000.0;
        engine::LibdjinteropEngineCueWriter writer(pathToUtf8(engineRoot));
        seabass::testing::writeFileAtRate(engineRoot / "song.mp3", 44100);  // no cues without a rate (#433)
        writer.writeHotCues(sourceId, {turnedRound, normal});

        engine::LibdjinteropEngineReader readerAfter(pathToUtf8(engineRoot));
        const auto after = seabass::application::ScanLibrary(readerAfter).execute();
        require(after.size() == 1, "the Engine library reads back as one track");
        if (!after.empty()) {
            const CuePoint *slot2 = findHot(after.front().cues, 2);
            const CuePoint *slot3 = findHot(after.front().cues, 3);
            require(slot2 && slot2->isLoop && slot2->positionMs == 10000.0 && slot2->loopEndMs == 10000.0,
                    "Engine's turned-round loop reads clamped (end read "
                        + std::to_string(slot2 ? slot2->loopEndMs : -1.0) + ", wanted 10000)");
            require(slot3 && slot3->isLoop && slot3->loopEndMs == 24000.0,
                    "a normal Engine loop keeps its end (read " + std::to_string(slot3 ? slot3->loopEndMs : -1.0)
                        + ", wanted 24000)");
        }
        caseDone("4 (Engine loop with end before start reads clamped; normal loop untouched)");
    }

    // 5. The round trip the clamp is for: a stick holding the turned-round
    // loop and one holding the clamped loop are the same loop to a sync, so
    // no difference is planned between them.
    {
        rekordbox::RawHotCueEntry turnedRound;
        turnedRound.hotCueNumber = 1;
        turnedRound.timeMs = 10000;
        turnedRound.isLoop = true;
        turnedRound.loopEndMs = 5000;
        MapSource source;
        source.files["USBANLZ/P001/00000001/ANLZ0000.EXT"] = anlzFile(
            {rekordbox::AnlzCueCodec::encodeHotCues({turnedRound}, rekordbox::CueListTypeHot)});
        const auto cues = rekordbox::readAnalysisFileCues(source, AnalyzePath);
        require(cues && cues->size() == 1, "the turned-round loop reads as one cue");
        if (cues && !cues->empty()) {
            CuePoint clamped{CuePoint::Kind::Hot, 1, 10000.0, "", ""};
            clamped.isLoop = true;
            clamped.loopEndMs = 10000.0;
            require(sameCuePlace(cues->front(), clamped, CueFallbackToleranceMs),
                    "the clamped read and a zero-length loop at the same place are one cue to a sync");
        }
        caseDone("5 (a turned-round loop and its clamped form compare as the same cue)");
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    return 0;
}
