// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The digests Update Backup Stick (#348) tells beat grids and waveforms by:
// the same content gives the same, another content another, and what is there
// and cannot be followed is never "none".

#include "infrastructure/local/analysis_digests.hpp"

#include "infrastructure/compression/zlib_compressor.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "scratch_path.hpp"

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace seabass;
using application::RowAnalysis;
namespace local = infrastructure::local;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

std::string bigEndian(std::uint64_t value, int bytes)
{
    std::string text;
    for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8) {
        text += static_cast<char>(value >> shift & 0xff);
    }
    return text;
}

std::string section(const std::string &tag, const std::string &body)
{
    return tag + bigEndian(16, 4) + bigEndian(16 + body.size(), 4) + bigEndian(0, 4) + body;
}

std::string analysisFile(const std::string &sections)
{
    return "PMAI" + bigEndian(12, 4) + bigEndian(12 + sections.size(), 4) + sections;
}

class MapSource : public infrastructure::rekordbox::AnlzByteSource
{
public:
    std::map<std::string, std::string> files;
    std::string damagedFile;
    int reads = 0;

    std::optional<std::string> read(const std::string &path, bool *damaged = nullptr) override
    {
        ++reads;
        if (path == damagedFile) {
            if (damaged != nullptr) {
                *damaged = true;
            }
            return std::nullopt;
        }
        const auto found = files.find(path);
        return found == files.end() ? std::nullopt : std::optional<std::string>(found->second);
    }
};

const std::string Folder = "USBANLZ/P000/00000001/ANLZ0000";

RowAnalysis of(const std::shared_ptr<MapSource> &source)
{
    domain::Track row;
    row.analysisFile = "/PIONEER/" + Folder + ".DAT";
    return local::AnalysisFileDigests(source).of(row);
}

void analysisFiles()
{
    const auto source = std::make_shared<MapSource>();
    const auto fill = [&source] {
        source->damagedFile.clear();
        source->files[Folder + ".DAT"] =
            analysisFile(section("PPTH", "a path") + section("PQTZ", "beats") + section("PWAV", "preview"));
        source->files[Folder + ".EXT"] = analysisFile(section("PCO2", "cues") + section("PWV3", "scroll"));
        source->files[Folder + ".2EX"] = analysisFile(section("PWV7", "detail") + section("PWV6", "overview"));
    };
    fill();
    const RowAnalysis whole = of(source);
    check(whole.grid && !whole.grid->empty() && whole.waveforms && !whole.waveforms->empty() && !whole.gridUnread
              && !whole.waveformsUnread,
          "a track's grid and waveforms have a digest each");

    source->files[Folder + ".DAT"] =
        analysisFile(section("PPTH", "elsewhere") + section("PQTZ", "beats") + section("PWAV", "preview"));
    source->files[Folder + ".EXT"] = analysisFile(section("PCO2", "other cues") + section("PWV3", "scroll"));
    RowAnalysis now = of(source);
    check(now.grid == whole.grid && now.waveforms == whole.waveforms, "the path and the cues in the files are no part of them");

    source->files[Folder + ".DAT"] =
        analysisFile(section("PPTH", "a path") + section("PQTZ", "moved") + section("PWAV", "preview"));
    now = of(source);
    check(now.grid && now.grid != whole.grid && now.waveforms == whole.waveforms, "another grid is told, alone");

    const std::pair<std::string, std::string> others[] = {
        {".DAT", section("PQTZ", "beats") + section("PWAV", "another")},
        {".EXT", section("PWV3", "another")},
        {".2EX", section("PWV6", "another")},
        {".EXT", section("PCO2", "cues")},
        {".EXT", section("PWV5", "scroll")},
    };
    for (const auto &[file, sections] : others) {
        fill();
        source->files[Folder + file] = analysisFile(sections);
        now = of(source);
        check(now.grid == whole.grid && now.waveforms && now.waveforms != whole.waveforms,
              "another waveform is told, alone: " + file + " " + sections.substr(0, 4));
    }

    fill();
    source->files[Folder + ".DAT"] = analysisFile(section("PPTH", "a path") + section("PQTZ", "") + section("PWAV", ""));
    source->files.erase(Folder + ".EXT");
    source->files.erase(Folder + ".2EX");
    now = of(source);
    check(now.grid == "" && now.waveforms == "" && !now.gridUnread && !now.waveformsUnread,
          "no beats and no waveforms are none, and the newer files need not be there");

    // There and not to be followed.
    for (const std::string file : {".DAT", ".EXT", ".2EX"}) {
        const std::string bytes = [&] {
            fill();
            return source->files[Folder + file];
        }();
        for (const std::string &broken : {bytes.substr(0, bytes.size() - 3), bytes + "xy", std::string("nothing"), std::string()}) {
            source->files[Folder + file] = broken;
            now = of(source);
            if (file == ".2EX" && broken.size() > bytes.size()) {
                // Only its overview is read, which is whole.
                check(now.waveforms == whole.waveforms, "bytes after the overview are not looked at");
                continue;
            }
            check(now.waveformsUnread && !now.waveforms && now.gridUnread == (file == ".DAT")
                      && now.grid.has_value() == (file != ".DAT"),
                  "a damaged " + file + " of " + std::to_string(broken.size()) + " bytes is unread");
        }
        fill();
        source->damagedFile = Folder + file;
        now = of(source);
        check(now.waveformsUnread && now.gridUnread == (file == ".DAT"), "one that cannot be read is too: " + file);
    }

    fill();
    source->files.erase(Folder + ".DAT");
    now = of(source);
    check(now.gridUnread && now.waveformsUnread, "a named file that is not there is unread, not a grid taken away");

    now = local::AnalysisFileDigests(source).of(domain::Track());
    check(now.grid == "" && now.waveforms == "", "a row that names none has none");

    fill();
    domain::Track row;
    row.analysisFile = "/PIONEER/" + Folder + ".DAT";
    local::AnalysisFileDigests digests(source);
    const RowAnalysis first = digests.of(row);
    const int reads = source->reads;
    check(digests.of(row).grid == first.grid && source->reads == reads, "the second library's row reads nothing again");
}

std::string blob(const std::string &record)
{
    return bigEndian(record.size(), 4) + infrastructure::compression::compress(record);
}

std::string markers(int count, int at)
{
    std::string text = bigEndian(static_cast<std::uint64_t>(count), 8);
    for (int i = 0; i < count; ++i) {
        text += std::string(23, '\0') + static_cast<char>(at + i);
    }
    return text;
}

std::string beatData(const std::string &analysed, const std::string &used)
{
    // 44100.0 and 44100 * 300 as doubles.
    return bigEndian(0x40e5888000000000ULL, 8) + bigEndian(0x41693cda00000000ULL, 8) + std::string(1, '\1') + analysed + used;
}

void engineRows()
{
    const std::filesystem::path root = testing::scratchRoot() / "analysis_digests" / "Engine Library";
    std::filesystem::create_directories(root / "Database2");
    sqlite3 *db = nullptr;
    require(sqlite3_open(pathToUtf8(root / "Database2" / "m.db").c_str(), &db) == SQLITE_OK, "a database");
    const auto exec = [&db](const std::string &sql) {
        require(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, sql + ": " + sqlite3_errmsg(db));
    };
    exec("CREATE TABLE Information (id INTEGER PRIMARY KEY, uuid TEXT, schemaVersionMajor INTEGER, "
         "schemaVersionMinor INTEGER, schemaVersionPatch INTEGER)");
    exec("INSERT INTO Information VALUES (1, 'a-library', 3, 0, 0)");
    exec("CREATE TABLE Track (id INTEGER PRIMARY KEY, path TEXT, isAnalyzed, isBeatGridLocked, bpm, bpmAnalyzed, key)");
    exec("CREATE TABLE PerformanceData (trackId INTEGER PRIMARY KEY, trackData BLOB, overviewWaveFormData BLOB, beatData BLOB)");
    const auto add = [&](int id, const std::optional<std::string> &beats, const std::optional<std::string> &overview) {
        exec("INSERT INTO Track (id, path) VALUES (" + std::to_string(id) + ", 'song')");
        sqlite3_stmt *insert = nullptr;
        require(sqlite3_prepare_v2(db, "INSERT INTO PerformanceData VALUES (?1, NULL, ?2, ?3)", -1, &insert, nullptr) == SQLITE_OK,
                "an insert");
        sqlite3_bind_int(insert, 1, id);
        int at = 2;
        for (const auto *value : {&overview, &beats}) {
            if (*value) {
                sqlite3_bind_blob(insert, at, (*value)->data(), static_cast<int>((*value)->size()), SQLITE_TRANSIENT);
            }
            ++at;
        }
        require(sqlite3_step(insert) == SQLITE_DONE, "inserted");
        sqlite3_finalize(insert);
    };
    const std::string grid = beatData(markers(2, 1), markers(2, 1));
    const std::string overview = bigEndian(2, 8) + bigEndian(2, 8) + bigEndian(0, 8) + "abcdef" + "xyz";
    add(1, blob(grid), blob(overview));
    // The same, stored without compression by another program.
    std::string stored;
    {
        std::string plain = "\x78\x01\x01";
        const auto size = static_cast<std::uint16_t>(grid.size());
        plain += static_cast<char>(size & 0xff);
        plain += static_cast<char>(size >> 8);
        plain += static_cast<char>(~size & 0xff);
        plain += static_cast<char>((~size >> 8) & 0xff);
        std::uint32_t a = 1;
        std::uint32_t b = 0;
        for (const char c : grid) {
            a = (a + static_cast<unsigned char>(c)) % 65521;
            b = (b + a) % 65521;
        }
        stored = bigEndian(grid.size(), 4) + plain + grid + bigEndian(b << 16 | a, 4);
    }
    add(2, stored, blob(overview));
    add(3, blob(beatData(markers(2, 1), markers(2, 5))), blob(overview));
    add(4, blob(grid), blob(bigEndian(2, 8) + bigEndian(2, 8) + bigEndian(0, 8) + "abcdeX" + "xyz"));
    add(5, std::nullopt, std::nullopt);
    add(6, blob(beatData(markers(0, 0), markers(0, 0))), blob(bigEndian(0, 8) + bigEndian(0, 8) + bigEndian(0, 8) + "xyz"));
    add(7, blob(beatData(markers(0, 0), markers(2, 1))), blob(overview));
    add(8, blob(grid).substr(0, 20), blob(overview).substr(0, 14));
    sqlite3_close(db);

    local::EngineAnalysisDigests digests(pathToUtf8(root));
    const auto row = [&digests](const std::string &id) {
        domain::Track track;
        track.sourceId = id;
        return digests.of(track);
    };
    const RowAnalysis one = row("1");
    check(one.grid && !one.grid->empty() && one.waveforms && !one.waveforms->empty(), "an Engine row has a digest of each");
    check(stored != blob(grid) && row("2").grid == one.grid, "compressed otherwise, it is the same grid");
    check(row("3").grid && row("3").grid != one.grid && row("3").waveforms == one.waveforms, "a moved grid in use is another");
    check(row("4").grid == one.grid && row("4").waveforms && row("4").waveforms != one.waveforms, "another overview is told, alone");
    check(row("5").grid == "" && row("5").waveforms == "" && !row("5").gridUnread, "a row without either has none");
    check(row("6").grid == "" && row("6").waveforms == "", "nor has one whose records hold nothing");
    check(row("7").grid && !row("7").grid->empty(), "a grid in use counts without an analysed one");
    check(row("8").gridUnread && !row("8").grid && row("8").waveformsUnread && !row("8").waveforms, "damaged records are unread");
    for (const std::string id : {"99", "no number"}) {
        check(row(id).gridUnread && row(id).waveformsUnread, "a row that is not there is unread: " + id);
    }
    domain::Track track;
    track.sourceId = "1";
    const RowAnalysis nowhere = local::EngineAnalysisDigests(pathToUtf8(root / "nowhere")).of(track);
    check(nowhere.gridUnread && nowhere.waveformsUnread, "and so is every row of a library that is not there");
}

}  // namespace

int main()
{
    analysisFiles();
    engineRows();
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
