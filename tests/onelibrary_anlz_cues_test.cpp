// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #59: a OneLibrary track's cues are the ones in the analysis file
// its row names (content.analysisDataFilePath), not the rows of
// exportLibrary.db's cue table. A CDJ-3000X showed the file where the two
// disagreed, and an OMNIS-DUO wrote its own pads into the file alone. Checked here on a
// copy of the anonymized fixture, whose exportLibrary.db names an analysis
// file for every row:
//
// 1. the reader takes the file's cues, with the table planted to disagree;
// 2. the writer writes the file (through RekordboxCueWriter) and the table,
//    leaves a file that already holds the cues alone, and announces every
//    file it is about to write so a save can back it up;
// 3. the Sync pairing finds no conflict where only the table disagrees,
//    and does not pair a OneLibrary row with Engine when a DeviceLibrary
//    row names its analysis file.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/use_cases/onelibrary_sync_rows.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "domain/track.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "fixture_copy.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;
using seabass::domain::CuePoint;
using seabass::domain::Track;
using namespace seabass::infrastructure;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

CuePoint hot(int slot, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = slot;
    cue.positionMs = ms;
    return cue;
}

CuePoint memory(double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = ms;
    return cue;
}

// Replaces one row's cue-table rows with `cues`, the way a table that no
// player reads can drift from the file.
void plantTableCues(const std::string &pioneerRoot, const std::string &contentId, const std::vector<CuePoint> &cues)
{
    onelibrary::SqlCipherLibrary lib;
    onelibrary::SqlCipherDb db(lib, onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot), /*readOnly=*/false);
    db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot)));
    db.exec("DELETE FROM cue WHERE content_id = " + contentId + ";");
    for (const auto &cue : cues) {
        const long long in = static_cast<long long>(cue.positionMs * 1000.0);
        db.exec("INSERT INTO cue (content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES ("
                + contentId + ", " + std::to_string(cue.kind == CuePoint::Kind::Hot ? cue.hotCueNumber : 0)
                + ", 0, 0, " + std::to_string(in) + ", " + std::to_string(in) + ");");
    }
}

// The cue table's rows for one content row, as (kind, inUsec).
std::multiset<std::pair<long long, long long>> tableCues(const std::string &pioneerRoot, const std::string &contentId)
{
    onelibrary::SqlCipherLibrary lib;
    onelibrary::SqlCipherDb db(lib, onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot), /*readOnly=*/true);
    db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot)));
    onelibrary::SqlCipherStatement rows(db, "SELECT kind, inUsec FROM cue WHERE content_id = ?");
    rows.bindInt64(1, std::stoll(contentId));
    std::multiset<std::pair<long long, long long>> out;
    while (rows.step()) {
        out.insert({rows.columnInt64(0), rows.columnInt64(1)});
    }
    return out;
}

std::vector<CuePoint> fileCues(const std::string &pioneerRoot, const std::string &analysisFile)
{
    rekordbox::FilesystemAnlzSource source(pioneerRoot);
    auto cues = rekordbox::readAnalysisFileCues(source, analysisFile);
    return cues ? *cues : std::vector<CuePoint>{};
}

const Track *bySourceId(const std::vector<Track> &tracks, const std::string &id)
{
    for (const auto &t : tracks) {
        if (t.sourceId == id) {
            return &t;
        }
    }
    return nullptr;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: onelibrary_anlz_cues_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = seabass::pathFromUtf8(argv[1]) / "rekordbox";
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_onelibrary_anlz_cues_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path pioneer = scratch / "PIONEER";
    seabass::testing::copyPioneerFixture(fixture, pioneer, ec);
    if (ec) {
        std::cerr << "could not copy the fixture: " << ec.message() << "\n";
        return 2;
    }
    const std::string root = seabass::pathToUtf8(pioneer);

    // Pick the rows from what the catalogs say, not from ids written down
    // here: one row DeviceLibrary also lists (by analysis file), and one
    // only OneLibrary holds, each with an analysis file holding cues.
    std::vector<Track> deviceLibrary = rekordbox::KaitaiRekordboxReader(root).readTracks();
    std::set<std::string> deviceLibraryFiles;
    for (const auto &t : deviceLibrary) {
        deviceLibraryFiles.insert(t.analysisFile);
    }
    std::vector<Track> catalog = onelibrary::OneLibraryReader(root).readTracks();
    const Track *shared = nullptr;
    const Track *ownOnly = nullptr;
    for (const auto &t : catalog) {
        if (t.analysisFile.empty() || fileCues(root, t.analysisFile).empty()) {
            continue;
        }
        if (!shared && deviceLibraryFiles.count(t.analysisFile)) {
            shared = &t;
        } else if (!ownOnly && !deviceLibraryFiles.count(t.analysisFile)) {
            ownOnly = &t;
        }
    }
    if (!shared || !ownOnly) {
        std::cerr << "the fixture no longer has the rows this test needs\n";
        return 2;
    }
    const Track sharedRow = *shared;
    const Track ownRow = *ownOnly;
    // Expected total, pinned, so a reader that read nothing cannot pass.
    check(catalog.size() == 1644, "OneLibrary lists 1644 rows, found " + std::to_string(catalog.size()));
    check(sharedRow.cues.empty(), "readTracks() is the catalog alone, no cues");

    // --- 1. Reader: the file wins over a table planted to disagree ---
    {
        const std::vector<CuePoint> inFile = fileCues(root, ownRow.analysisFile);
        plantTableCues(root, ownRow.sourceId, {hot(1, 1234.0), hot(2, 5678.0), memory(91011.0), hot(7, 4242.0)});
        check(!seabass::domain::cueSetsEqual(inFile, {hot(1, 1234.0), hot(2, 5678.0), memory(91011.0), hot(7, 4242.0)}),
              "the planted table really differs from the file");

        const std::vector<Track> tracks = onelibrary::OneLibraryReader(root).readAll();
        const Track *read = bySourceId(tracks, ownRow.sourceId);
        check(read != nullptr, "the OneLibrary-only row is read");
        if (read) {
            check(seabass::domain::cueSetsEqual(read->cues, inFile),
                  "OneLibrary cues are the analysis file's (" + std::to_string(inFile.size()) + "), read "
                      + std::to_string(read->cues.size()));
            check(read->analysisFile == ownRow.analysisFile, "the row's analysis file is carried");
            check(read->metadataModifiedAt > 0, "the cues' edit time is the analysis file's");
        }
        // The progressive read agrees with readAll().
        std::vector<Track> staged = onelibrary::OneLibraryReader(root).readTracks();
        onelibrary::OneLibraryReader(root).fillCues(staged);
        const Track *stagedRow = bySourceId(staged, ownRow.sourceId);
        check(stagedRow && seabass::domain::cueSetsEqual(stagedRow->cues, inFile),
              "readTracks() + fillCues() reads the file too");
        std::cout << "reader: cues come from the analysis file\n";
    }

    // --- 3a. No false conflict where only the table disagrees ---
    {
        const std::vector<Track> tracks = onelibrary::OneLibraryReader(root).readAll();
        const Track *read = bySourceId(tracks, ownRow.sourceId);
        Track engine = read ? *read : ownRow;
        engine.format = "engine";
        engine.sourceId = "9001";
        engine.analysisFile.clear();
        engine.cues = fileCues(root, ownRow.analysisFile);
        const auto plans = seabass::application::SyncLibraries().execute(
            {engine}, seabass::application::oneLibraryRowsToPairWithEngine(deviceLibrary, tracks), {}, {});
        bool matched = false;
        bool actionable = false;
        for (const auto &plan : plans) {
            if (plan.match.trackB.sourceId == ownRow.sourceId) {
                matched = true;
                actionable = actionable || plan.direction != seabass::domain::SyncPlan::Direction::None;
            }
        }
        check(matched, "the Engine copy is matched to the OneLibrary-only row");
        check(!actionable, "Engine holding the file's cues is in step with OneLibrary, whatever the table says");
        std::cout << "planner: no conflict from the cue table\n";
    }

    // --- 3b. A row sharing a DeviceLibrary analysis file is not paired ---
    {
        Track deviceRow;
        deviceRow.format = "rekordbox";
        deviceRow.sourceId = "1";
        deviceRow.filePath = "/elsewhere/another-copy.mp3";
        // Padded, as export.pdb's fixed-length strings arrive.
        deviceRow.analysisFile = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT   ";
        Track sharing;
        sharing.format = "onelibrary";
        sharing.sourceId = "11";
        sharing.filePath = "/stick/Contents/one.mp3";
        // Spelled with other case: the stick's filesystem does not care.
        sharing.analysisFile = "/PIONEER/USBANLZ/p001/00000001/ANLZ0000.DAT";
        Track samePath;
        samePath.format = "onelibrary";
        samePath.sourceId = "12";
        samePath.filePath = "/elsewhere/another-copy.mp3";
        samePath.analysisFile = "/PIONEER/USBANLZ/P002/00000002/ANLZ0000.DAT";
        Track own;
        own.format = "onelibrary";
        own.sourceId = "13";
        own.filePath = "/stick/Contents/three.mp3";
        own.analysisFile = "/PIONEER/USBANLZ/P003/00000003/ANLZ0000.DAT";
        Track noFile;
        noFile.format = "onelibrary";
        noFile.sourceId = "14";
        noFile.filePath = "/stick/Contents/four.mp3";
        // Names no analysis file: nothing a player reads to sync.
        const auto rows =
            seabass::application::oneLibraryRowsToPairWithEngine({deviceRow}, {sharing, samePath, own, noFile});
        check(rows.size() == 1 && rows.front().sourceId == "13",
              "only the row no DeviceLibrary row speaks for is paired, got " + std::to_string(rows.size()));

        // Matched against every row, then narrowed. Three Engine copies of
        // one song: two have OneLibrary rows DeviceLibrary speaks for, one
        // has a row only OneLibrary holds. No audio on the stick (sizes 0),
        // so a copy whose own row was taken out before matching fell back
        // to the name and landed on the OneLibrary-only row: three plans
        // onto one file (WHALESHARK2 copy, 2026-10-03).
        {
            const auto song = [](const std::string &format, const std::string &id, const std::string &path,
                                 const std::string &anlz) {
                Track t;
                t.format = format;
                t.sourceId = id;
                t.title = "Reflection";
                t.artist = "Someone";
                t.durationSeconds = 300;
                t.filePath = path;
                t.filename = path.substr(path.rfind('/') + 1);
                t.analysisFile = anlz;
                return t;
            };
            std::vector<Track> device = {song("rekordbox", "1", "/s/Contents/14_r.mp3", "/PIONEER/USBANLZ/P1/A/ANLZ0000.DAT"),
                                         song("rekordbox", "2", "/s/Contents/200_r.mp3", "/PIONEER/USBANLZ/P2/A/ANLZ0000.DAT")};
            std::vector<Track> one = {song("onelibrary", "10", "/s/Contents/14_r.mp3", "/PIONEER/USBANLZ/P1/A/ANLZ0000.DAT"),
                                      song("onelibrary", "11", "/s/Contents/200_r.mp3", "/PIONEER/USBANLZ/P2/A/ANLZ0000.DAT"),
                                      song("onelibrary", "12", "/s/Contents/055_r.mp3", "/PIONEER/USBANLZ/P3/A/ANLZ0000.DAT")};
            std::vector<Track> engineCopies = {song("engine", "100", "/s/Contents/14_r.mp3", ""),
                                               song("engine", "101", "/s/Contents/200_r.mp3", ""),
                                               song("engine", "102", "/s/Contents/055_r.mp3", "")};
            for (auto &t : engineCopies) {
                t.cues = {hot(1, 1000.0), hot(2, 2000.0), hot(3, 3000.0)};
            }
            int ontoTheOnlyRow = 0;
            for (const auto &plan :
                 seabass::application::planEngineWithOneLibrary(engineCopies, one, device, {}, {})) {
                if (plan.match.trackB.sourceId == "12" && plan.direction != seabass::domain::SyncPlan::Direction::None) {
                    ++ontoTheOnlyRow;
                    check(plan.match.trackA.sourceId == "102",
                          "only the Engine copy of the same file plans onto the OneLibrary-only row, not "
                              + plan.match.trackA.filename);
                }
                check(plan.match.trackB.sourceId == "12", "no plan onto a OneLibrary row DeviceLibrary speaks for");
            }
            check(ontoTheOnlyRow == 1, "one plan onto the OneLibrary-only row, got " + std::to_string(ontoTheOnlyRow));
        }

        // On the fixture: the shared row is never offered to the Engine pair.
        const std::vector<Track> tracks = onelibrary::OneLibraryReader(root).readTracks();
        const auto fixtureRows = seabass::application::oneLibraryRowsToPairWithEngine(deviceLibrary, tracks);
        check(bySourceId(fixtureRows, sharedRow.sourceId) == nullptr,
              "the fixture row sharing a DeviceLibrary analysis file is left to the DeviceLibrary pair");
        check(bySourceId(fixtureRows, ownRow.sourceId) != nullptr, "the OneLibrary-only fixture row is paired");
        std::cout << "planner: a shared analysis file is decided once\n";
    }

    // --- 2. Writer: the file through RekordboxCueWriter, then the table ---
    {
        const std::vector<CuePoint> wanted = {hot(1, 2000.0), hot(3, 64000.0), memory(32000.0)};
        std::vector<std::string> written;
        rekordbox::RekordboxCueWriter::setAfterWriteForTesting(
            [&written](const std::string &path) { written.push_back(path); });
        std::vector<std::string> announced;
        {
            onelibrary::OneLibraryCueWriter writer(root);
            const std::vector<std::string> declared = writer.cueFilesForPath(ownRow.filePath);
            check(!declared.empty(), "the writer names the analysis files it may write");
            writer.setBeforeCueFileWrite([&announced](const std::string &file) { announced.push_back(file); });
            writer.writeCuesForPath(ownRow.filePath, wanted);
            writer.finishWriting();
            const std::string ext = rekordbox::extAnlzPath(root, ownRow.analysisFile);
            check(std::find(written.begin(), written.end(), ext) != written.end(),
                  "the .EXT was written through RekordboxCueWriter");
            check(std::find(announced.begin(), announced.end(), ext) != announced.end(),
                  "the .EXT was announced before it was written, for a backup");
            check(std::find(declared.begin(), declared.end(), ext) != declared.end(),
                  "cueFilesForPath() names the .EXT");
        }
        check(seabass::domain::cueSetsEqual(fileCues(root, ownRow.analysisFile), wanted),
              "the analysis file holds the written cues");
        const auto table = tableCues(root, ownRow.sourceId);
        const std::multiset<std::pair<long long, long long>> expectedTable = {
            {1, 2000000}, {3, 64000000}, {0, 32000000}};
        check(table == expectedTable, "the cue table is kept in step, " + std::to_string(table.size()) + " rows");
        const std::vector<Track> tracks = onelibrary::OneLibraryReader(root).readAll();
        const Track *read = bySourceId(tracks, ownRow.sourceId);
        check(read && seabass::domain::cueSetsEqual(read->cues, wanted), "the reader sees the written cues");

        // The same cues again: the file already holds them and is left alone.
        written.clear();
        {
            onelibrary::OneLibraryCueWriter writer(root);
            writer.writeCuesForPath(ownRow.filePath, wanted);
            writer.finishWriting();
        }
        check(written.empty(), "a file that already holds the cues is not rewritten");

        // A row DeviceLibrary shares: one file, so DeviceLibrary reads what
        // the OneLibrary write put there.
        written.clear();
        {
            onelibrary::OneLibraryCueWriter writer(root);
            writer.writeCuesForPath(sharedRow.filePath, wanted);
            writer.finishWriting();
        }
        rekordbox::RekordboxCueWriter::setAfterWriteForTesting({});
        std::vector<Track> deviceAfter = rekordbox::KaitaiRekordboxReader(root).readAll();
        bool sawShared = false;
        for (const auto &t : deviceAfter) {
            if (t.analysisFile == sharedRow.analysisFile) {
                sawShared = true;
                check(seabass::domain::cueSetsEqual(t.cues, wanted),
                      "DeviceLibrary reads the cues written for the OneLibrary row sharing its file");
            }
        }
        check(sawShared, "DeviceLibrary lists the shared analysis file");
        // A cue before the start of the track, or a loop ending at a time
        // that is not a number: left out, as the rekordbox writer leaves
        // it out of the files, and the other cues written, never a
        // negative or wrapped time in the table.
        {
            CuePoint badLoop = hot(2, 4000.0);
            badLoop.isLoop = true;
            badLoop.loopEndMs = std::nan("");
            struct LeftOut
            {
                std::vector<CuePoint> asked;
                std::vector<CuePoint> kept;
                std::multiset<std::pair<long long, long long>> table;
            };
            const std::vector<LeftOut> cases = {
                {{hot(1, 2000.0), memory(-3.0), hot(3, 64000.0)},
                 {hot(1, 2000.0), hot(3, 64000.0)},
                 {{1, 2000000}, {3, 64000000}}},
                {{badLoop, hot(4, 9000.0), memory(-std::numeric_limits<double>::infinity())},
                 {hot(4, 9000.0)},
                 {{4, 9000000}}},
            };
            for (const LeftOut &leftOut : cases) {
                std::string failure;
                try {
                    onelibrary::OneLibraryCueWriter writer(root);
                    writer.writeCuesForPath(ownRow.filePath, leftOut.asked);
                    writer.finishWriting();
                } catch (const std::exception &e) {
                    failure = e.what();
                }
                check(failure.empty(), "a cue at a time the table cannot hold fails no save: " + failure);
                check(seabass::domain::cueSetsEqual(fileCues(root, ownRow.analysisFile), leftOut.kept),
                      "the analysis file holds the other cues");
                const auto table = tableCues(root, ownRow.sourceId);
                check(table == leftOut.table,
                      "the cue table holds the other cues and no more, " + std::to_string(table.size()) + " rows");
                const std::vector<Track> after = onelibrary::OneLibraryReader(root).readAll();
                const Track *read = bySourceId(after, ownRow.sourceId);
                check(read && seabass::domain::cueSetsEqual(read->cues, leftOut.kept), "the reader sees the other cues");
            }
        }
        // The table fails after the file was written: the writer puts the
        // file back itself, for a caller with no backup to restore from
        // (the command line's mirror goes on after a failure).
        {
            const std::string ext = rekordbox::extAnlzPath(root, ownRow.analysisFile);
            // Read and closed before the writer runs: Windows will not
            // replace a file this test still holds open, and the writer's
            // write and its putting back would fail on the test, not on
            // the table.
            const std::string before = [&ext] {
                std::ifstream in(seabass::pathFromUtf8(ext), std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            }();
            bool sabotaged = false;
            rekordbox::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &path) {
                if (sabotaged || path != ext) {
                    return;
                }
                sabotaged = true;
                onelibrary::SqlCipherLibrary lib;
                onelibrary::SqlCipherDb db(lib, onelibrary::OneLibraryCueWriter::dbPathFor(root), /*readOnly=*/false);
                db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(onelibrary::OneLibraryCueWriter::dbPathFor(root)));
                db.exec("DROP TABLE cue;");
            });
            bool threw = false;
            try {
                onelibrary::OneLibraryCueWriter writer(root);
                writer.writeCuesForPath(ownRow.filePath, {hot(5, 7000.0)});
            } catch (const std::exception &) {
                threw = true;
            }
            rekordbox::RekordboxCueWriter::setAfterWriteForTesting({});
            std::ifstream after(seabass::pathFromUtf8(ext), std::ios::binary);
            const std::string now((std::istreambuf_iterator<char>(after)), std::istreambuf_iterator<char>());
            check(sabotaged && threw, "the cue table failed after the analysis file was written");
            check(now == before, "the writer put the analysis file back when the table failed");
        }
        // #296: the copy kept to put the file back is the whole file, or
        // nothing is written. Part of it was kept as the whole when its
        // read stopped early, and a put-back would have left a damaged
        // analysis file. On a fresh copy of the stick: the case above
        // dropped this one's cue table, and a write that fails at the
        // table puts the file back whatever the copy held, so "left as it
        // was" could not fail there.
        {
            const fs::path freshPioneer = scratch / "undo-image" / "PIONEER";
            std::error_code copyError;
            seabass::testing::copyPioneerFixture(fixture, freshPioneer, copyError);
            check(!copyError, "a fresh copy of the stick for the undo image: " + copyError.message());
            const std::string fresh = seabass::pathToUtf8(freshPioneer);
            // The track as the fresh stick spells it: beside its PIONEER.
            const std::string freshTrack = seabass::pathToUtf8(
                freshPioneer.parent_path() / seabass::pathFromUtf8(ownRow.filePath).lexically_relative(scratch));
            const std::string ext = rekordbox::extAnlzPath(fresh, ownRow.analysisFile);
            const std::string before = [&ext] {
                std::ifstream in(seabass::pathFromUtf8(ext), std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            }();
            bool armed = false;
            std::string failure;
            {
                const seabass::testing::ReadStops stops([&](const fs::path &read) -> std::optional<std::size_t> {
                    if (armed && seabass::pathToUtf8(read) == ext) {
                        return 100;
                    }
                    return std::nullopt;
                });
                try {
                    onelibrary::OneLibraryCueWriter writer(fresh);
                    // Only the read for the copy stops, not the writer's own.
                    writer.setBeforeCueFileWrite([&](const std::string &file) { armed = armed || file == ext; });
                    writer.writeCuesForPath(freshTrack, {hot(6, 8000.0)});
                    writer.finishWriting();
                } catch (const std::exception &e) {
                    failure = e.what();
                }
            }
            std::ifstream after(seabass::pathFromUtf8(ext), std::ios::binary);
            const std::string now((std::istreambuf_iterator<char>(after)), std::istreambuf_iterator<char>());
            check(armed, "the .EXT was about to be written");
            check(failure.find("could not be read whole before writing it") != std::string::npos,
                  "a copy that is not whole stops the write: '" + failure + "'");
            check(now == before, "the analysis file is left as it was");
        }
        std::cout << "writer: the analysis file first, the table in step\n";
    }

    // #415: an analysis file that cannot be looked at is still one of the
    // row's files.
    {
        const std::string ext = rekordbox::extAnlzPath(root, ownRow.analysisFile);
        if (seabass::testing::makeUnlookable(seabass::pathFromUtf8(ext))) {
            onelibrary::OneLibraryCueWriter writer(root);
            const std::vector<std::string> files = writer.cueFilesForContent(std::stoll(ownRow.sourceId));
            check(std::find(files.begin(), files.end(), ext) != files.end(),
                  "the .EXT that will not say is listed, " + std::to_string(files.size()) + " files");
        }
    }

    fs::remove_all(scratch, ec);
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "onelibrary_anlz_cues_test OK\n";
    return 0;
}
