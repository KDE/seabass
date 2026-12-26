// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #487: the path key composes Korean names given in jamo since 2fc51b528.
// A record that stores keys holds the old key of such a name, and read as
// it is, its entry is no longer found: Sync has no earlier state of the
// track, Seabass does not know its own analysis or grid. Each record folds
// the keys it reads again; where two lines then share a key, the one
// already under the key of today is kept.

#include <filesystem>
#include <functional>
#include <iostream>
#include <string>

#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::infrastructure::local;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "RED: " << what << "\n";
    }
}

// "한" in jamo (U+1112 U+1161 U+11AB), as a Mac lists it, and the key a
// Seabass before 2fc51b528 stored for it: the path lowercased, jamo kept.
const std::string Jamo = "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB";
const std::string Path = "Contents/" + Jamo + ".mp3";
const std::string OldKey = "contents/" + Jamo + ".mp3";

const std::function<void(const std::string &)> NoHook = [](const std::string &) {};

fs::path freshStick(const std::string &name)
{
    const fs::path root = seabass::testing::scratchRoot() / ("seabass_stored_path_keys_" + name);
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

AnalysisLedgerEntry analysed(const std::string &key, std::int64_t at)
{
    AnalysisLedgerEntry e;
    e.pathKey = key;
    e.fileSize = 1234567;
    e.fileMtimeUnix = 1764160000;
    e.inputRevision = 1;
    e.gridRevision = 2;
    e.keyRevision = 1;
    e.waveformRevision = 1;
    e.libraryVersion = "0.3.0";
    e.tempoMin = "70.00";
    e.tempoMax = "180.00";
    e.key = "F#m";
    e.keyWritten = true;
    e.analysedAtUnix = at;
    return e;
}

}  // namespace

int main()
{
    const std::string key = application::normalizedPathKey(Path);
    if (key == OldKey) {
        std::cout << "setup: the path key does not compose jamo, nothing to show\n";
        return 1;
    }

    // The analysis ledger: an old line is found under today's key, and of
    // two lines that then share it, today's is kept.
    {
        const fs::path stick = freshStick("analysis");
        std::string error;
        check(writeAnalysisLedger(stick, {{OldKey, analysed(OldKey, 1764163600)}}, NoHook, &error), "setup: analysis ledger: " + error);
        const AnalysisLedger read = readAnalysisLedger(stick, &error);
        check(read.count(key) == 1 && read.at(key).pathKey == key, "analysis ledger: the old key's line is not found under today's key");
        check(read.count(OldKey) == 0, "analysis ledger: the old key is still there");

        AnalysisLedger both{{OldKey, analysed(OldKey, 1764163600)}, {key, analysed(key, 1764100000)}};
        check(writeAnalysisLedger(stick, both, NoHook, &error), "setup: analysis ledger with both: " + error);
        const AnalysisLedger merged = readAnalysisLedger(stick, &error);
        check(merged.size() == 1 && merged.count(key) == 1 && merged.at(key).analysedAtUnix == 1764100000,
              "analysis ledger: of two lines of one key, today's is not the one kept");
        fs::remove_all(stick);
    }

    // The beat grid ledger.
    {
        const fs::path stick = freshStick("grids");
        std::string error;
        check(writeBeatGridLedger(stick, {{OldKey, std::string(64, 'a')}, {"contents/b.mp3", std::string(64, 'b')}}, &error),
              "setup: beat grid ledger: " + error);
        const BeatGridLedger read = readBeatGridLedger(stick, &error);
        check(read.count(key) == 1 && read.at(key) == std::string(64, 'a'), "beat grid ledger: the old key's line is not found under today's key");
        check(read.count("contents/b.mp3") == 1 && read.size() == 2, "beat grid ledger: another line went");

        check(writeBeatGridLedger(stick, {{OldKey, std::string(64, 'a')}, {key, std::string(64, 'c')}}, &error),
              "setup: beat grid ledger with both: " + error);
        const BeatGridLedger merged = readBeatGridLedger(stick, &error);
        check(merged.size() == 1 && merged.count(key) == 1 && merged.at(key) == std::string(64, 'c'),
              "beat grid ledger: of two lines of one key, today's is not the one kept");
        fs::remove_all(stick);
    }

    // The record of the last Sync after rekordbox Export: a track and a
    // playlist member.
    {
        const fs::path stick = freshStick("baseline");
        domain::RekordboxBaseline baseline;
        baseline.pdbSequence = 7;
        domain::BaselineTrack track;
        track.pathKey = OldKey;
        track.stickRelativePath = Path;
        track.pdbId = 1;
        baseline.tracks.push_back(track);
        domain::BaselinePlaylist list;
        list.id = 1;
        list.path = "List";
        list.members = {OldKey};
        baseline.playlists.push_back(list);
        std::string error;
        check(writeRekordboxBaseline(stick, baseline, [](const std::string &) {}, &error), "setup: baseline: " + error);
        const std::optional<domain::RekordboxBaseline> read = readRekordboxBaseline(stick, &error);
        check(read && read->findTrack(key) != nullptr, "baseline: the old key's track is not found under today's key");
        check(read && read->findPlaylist(1) != nullptr && read->findPlaylist(1)->members == std::vector<std::string>{key},
              "baseline: the playlist's member is not under today's key");
        fs::remove_all(stick);
    }

    // The cue origins: kept in a file chosen by the key, so the old key's
    // record is looked for in its own file as well.
    {
        const fs::path stick = freshStick("cue-origins");
        domain::CueOrigins record{OldKey, "/" + Path, {}};
        domain::CuePoint before;
        before.positionMs = 1000.0;
        domain::CuePoint after = before;
        after.positionMs = 1004.0;
        record = domain::withCueMoves(record, "rekordbox", {before}, {after}, "align-cues", 1764000000);
        StickCueOriginsStore store(stick);
        store.keep(record);
        const CueOriginsLookup found = store.find(key);
        check(found.status == CueOriginsLookup::Status::Found && found.record.cues == record.cues,
              "cue origins: the old key's record is not found under today's key");
        fs::remove_all(stick);
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
