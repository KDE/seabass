// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR
// LicenseRef-KDE-Accepted-GPL

// An Engine DJ 5.4 library (schema 3.0.3) reads and takes a cue write as
// a 3.0.2 one does, and stays 3.0.3.
//
// The only difference 5.4 brings is a new table in m.db,
// OfflineStreamingMetadata, and 3.0.3 in the Information row. So over two
// copies of the committed anonymized fixture's Engine library (3.0.2), one
// made 3.0.3 the way Engine DJ 5.4 does it (the Information row says
// 3.0.3, the table created with Engine's own statement, one row in it):
//
// - libdjinterop loads it as schema_3_0_3 and verifies it;
// - every track reads back as in the 3.0.2 copy: titles, cues (hot cues,
//   memory cues, loops) and the beat grid of every analysed track;
// - a hot cue and a hot loop written through LibdjinteropEngineCueWriter
//   read back where they were written;
// - after the write the Information row is still the one row, at id 1,
//   saying 3.0.3, the table is still Engine's, and its row is untouched.
//
// Usage: engine_schema_3_0_3_test <tests/fixtures/anonymized_library>

#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "application/use_cases/scan_library.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::engine;
using seabass::domain::CuePoint;

namespace
{

// 1.0 reads one track's grid at a time; this gathers several by source id.
std::map<std::string, std::vector<seabass::domain::Beat>> readBeatGrids(const std::string &library,
                                                                        const std::vector<std::string> &ids)
{
    std::map<std::string, std::vector<seabass::domain::Beat>> grids;
    for (const auto &id : ids) {
        grids[id] = readBeatGrid(library, id);
    }
    return grids;
}

// Engine DJ 5.4's own statement, as sqlite_master keeps it.
const char *const OfflineTableSql = "CREATE TABLE OfflineStreamingMetadata ( \n"
                                    "\ttrackId INTEGER PRIMARY KEY, \n"
                                    "\tofflineValidUntil INTEGER, \n"
                                    "\tofflineRevalidateAt INTEGER, \n"
                                    "\tmanifestHash TEXT, \n"
                                    "\tlicenseSecurityToken TEXT, \n"
                                    "\tproductId TEXT, \n"
                                    "\tproductType TEXT, \n"
                                    "\taudioQuality TEXT, \n"
                                    "\taudioMode TEXT, \n"
                                    "\tFOREIGN KEY(trackId) REFERENCES Track(id) ON DELETE CASCADE ON UPDATE CASCADE \n"
                                    ")";

void writeSql(const std::string &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr);
    assert(opened == SQLITE_OK);
    char *message = nullptr;
    const int ran = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message);
    if (ran != SQLITE_OK) {
        std::cerr << sql << ": " << (message ? message : "?") << "\n";
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    assert(ran == SQLITE_OK);
}

// The first row of a query, every column as text ("NULL" for NULL), joined
// with '|'; and how many rows there were.
std::string firstRow(const std::string &file, const std::string &sql, int *rowCount = nullptr)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    assert(opened == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr);
    assert(prepared == SQLITE_OK);
    std::string out;
    int rows = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (rows++ > 0) {
            continue;
        }
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
            if (c > 0) {
                out += "|";
            }
            const unsigned char *value = sqlite3_column_text(stmt, c);
            out += value ? reinterpret_cast<const char *>(value) : "NULL";
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    if (rowCount) {
        *rowCount = rows;
    }
    return out;
}

fs::path copyOf(const fs::path &fixture, const fs::path &scratch, const char *name)
{
    // A copy, never the fixture itself: opening its m.db in place could
    // roll a journal into it or delete committed -wal/-shm files.
    const fs::path library = scratch / name / "Engine Library";
    fs::create_directories(library.parent_path());
    fs::copy(fixture / "engine", library, fs::copy_options::recursive);
    return library;
}

bool sameCues(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].kind != b[i].kind || a[i].hotCueNumber != b[i].hotCueNumber || a[i].isLoop != b[i].isLoop
            || a[i].positionMs != b[i].positionMs || a[i].loopEndMs != b[i].loopEndMs || a[i].color != b[i].color
            || a[i].comment != b[i].comment) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_schema_3_0_3_test "
                     "<tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "engine_schema_3_0_3";
    fs::remove_all(scratch);
    fs::create_directories(scratch);

    // Arrange: the fixture as it is (3.0.2), and a copy made 3.0.3.
    const fs::path older = copyOf(fixture, scratch, "3.0.2");
    const fs::path newer = copyOf(fixture, scratch, "3.0.3");
    const std::string newerDb = pathToUtf8(newer / "Database2" / "m.db");
    assert(firstRow(newerDb,
                    "SELECT id, schemaVersionMajor, schemaVersionMinor, "
                    "schemaVersionPatch FROM Information;")
           == "1|3|0|2");
    const std::string offlineTrack = firstRow(newerDb, "SELECT min(id) FROM Track;");
    writeSql(newerDb, "UPDATE Information SET schemaVersionPatch = 3;");
    writeSql(newerDb, std::string(OfflineTableSql) + ";");
    writeSql(newerDb, "INSERT INTO OfflineStreamingMetadata VALUES (" +
                        offlineTrack +
                        ", 1800000000, 1790000000, 'hash', 'token', 'product', "
                        "'TRACK', 'LOSSLESS', 'STEREO');");
    const std::string offlineRow = "1800000000|1790000000|hash|token|product|TRACK|LOSSLESS|STEREO";
    const std::string offlineQuery =
        "SELECT offlineValidUntil, offlineRevalidateAt, manifestHash, "
        "licenseSecurityToken, productId, productType, "
        "audioQuality, audioMode FROM OfflineStreamingMetadata WHERE trackId = "
        + offlineTrack + ";";

    // 1. libdjinterop knows it.
    {
        // version_name(), not load_database()'s out parameter: that one
        // is left unset for a Database2 library.
        auto db = djinterop::engine::load_database(pathToUtf8(newer));

        db.verify();

        assert(db.version_name() == "3.0.3");
    }
    std::cout << "case 1 (loads as schema 3.0.3 and verifies) OK\n";

    // 2. Every track reads as in the 3.0.2 copy.
    std::string written;
    {
        LibdjinteropEngineReader olderReader(pathToUtf8(older));
        LibdjinteropEngineReader newerReader(pathToUtf8(newer));

        const auto before = application::ScanLibrary(olderReader).execute();
        const auto after = application::ScanLibrary(newerReader).execute();

        assert(after.size() == 1564 && after.size() == before.size());
        size_t cues = 0;
        size_t loops = 0;
        std::vector<std::string> analysed;
        for (size_t i = 0; i < after.size(); ++i) {
            assert(after[i].sourceId == before[i].sourceId && after[i].title == before[i].title);
            assert(sameCues(after[i].cues, before[i].cues) && "the cues read the same");
            cues += after[i].cues.size();
            for (const auto &c : after[i].cues) {
                loops += c.isLoop ? 1 : 0;
            }
            if (after[i].bpm > 0) {
                analysed.push_back(after[i].sourceId);
            }
        }
        assert(cues > 0 && loops > 0 && "the fixture has cues and loops to compare");
        assert(!analysed.empty());

        const auto gridsBefore = readBeatGrids(pathToUtf8(older), analysed);
        const auto gridsAfter = readBeatGrids(pathToUtf8(newer), analysed);
        size_t withGrid = 0;
        assert(gridsAfter.size() == gridsBefore.size());
        for (const auto &[id, beats] : gridsAfter) {
            const auto &old = gridsBefore.at(id);
            assert(beats.size() == old.size());
            for (size_t b = 0; b < beats.size(); ++b) {
                assert(beats[b].timeMs == old[b].timeMs && beats[b].beatInBar == old[b].beatInBar);
            }
            withGrid += beats.empty() ? 0 : 1;
        }
        assert(withGrid > 0 && "some track has a beat grid to compare");
        written = analysed.front();
        std::cout << "case 2 (" << after.size() << " tracks, " << cues << " cues, " << loops << " loops, " << withGrid
                  << " beat grids read as in 3.0.2) OK\n";
    }

    // 3. A cue write.
    {
        CuePoint hot;
        hot.kind = CuePoint::Kind::Hot;
        hot.hotCueNumber = 1;
        hot.positionMs = 1000.0;
        CuePoint loop;
        loop.kind = CuePoint::Kind::Hot;
        loop.hotCueNumber = 2;
        loop.positionMs = 2000.0;
        loop.isLoop = true;
        loop.loopEndMs = 4000.0;
        LibdjinteropEngineCueWriter writer(pathToUtf8(newer));

        writer.writeHotCues(written, {hot, loop});

        LibdjinteropEngineReader reader(pathToUtf8(newer));
        // 1.0's reader reads the whole library; pick the written track out.
        std::optional<seabass::domain::Track> track;
        for (auto &candidate : reader.readAll()) {
            if (candidate.sourceId == written) {
                track = std::move(candidate);
            }
        }
        assert(track.has_value());
        bool sawHot = false;
        bool sawLoop = false;
        for (const auto &c : track->cues) {
            if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == 1 && !c.isLoop) {
                sawHot = std::abs(c.positionMs - 1000.0) < 1.0;
            }
            if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == 2 && c.isLoop) {
                sawLoop = std::abs(c.positionMs - 2000.0) < 1.0 && std::abs(c.loopEndMs - 4000.0) < 1.0;
            }
        }
        assert(sawHot && "the hot cue reads back where it was written");
        assert(sawLoop && "and the hot loop");
    }
    std::cout << "case 3 (a hot cue and a hot loop written and read back) OK\n";

    // 4. Still 3.0.3, the table and its row as they were.
    {
        int informationRows = 0;
        const std::string information = firstRow(newerDb,
                                                 "SELECT id, schemaVersionMajor, schemaVersionMinor, "
                                                 "schemaVersionPatch FROM Information;",
                                                 &informationRows);
        const std::string table = firstRow(newerDb,
                                           "SELECT sql FROM sqlite_master WHERE type = 'table' "
                                           "AND name = 'OfflineStreamingMetadata';");
        int offlineRows = 0;
        firstRow(newerDb, "SELECT trackId FROM OfflineStreamingMetadata;", &offlineRows);

        assert(informationRows == 1 && information == "1|3|0|3");
        assert(table == OfflineTableSql);
        assert(offlineRows == 1 && firstRow(newerDb, offlineQuery) == offlineRow);
        auto db = djinterop::engine::load_database(pathToUtf8(newer));
        db.verify();
        assert(db.version_name() == "3.0.3");
    }
    std::cout << "case 4 (still 3.0.3 after the write, OfflineStreamingMetadata "
                 "and its row intact) OK\n";

    std::cout << "all cases passed\n";
    return 0;
}
