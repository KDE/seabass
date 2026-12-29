// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #560: never two cues on one rekordbox pad. A cue Seabass moved, cleared
// or took out that rekordbox's export brought back goes again when Sync
// writes Engine's back over it (EngineUpdateReason::ExportBroughtBack).
// This writes the export's cues into a copy of a fixture track's analysis
// files, plans the Sync over a record that marks what Seabass replaced,
// writes the plan's cues as Sync does, and reads both generations of list
// back: the .DAT's legacy PCOB lists and the .EXT's PCO2 ones. Each pad
// holds one cue, Engine's or none, in both, and a memory cue Seabass took
// out is in neither.

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::domain;
using namespace seabass::infrastructure::rekordbox;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << "\n";
    if (!ok) {
        ++failures;
    }
}

const std::string StickRoot = "/stick/";
const std::string Relative = "Music/A.mp3";
const std::string Key = "music/a.mp3";

CuePoint hot(int pad, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

CuePoint memory(double ms)
{
    CuePoint cue;
    cue.positionMs = ms;
    return cue;
}

Track track(const std::string &format, const std::string &id, std::vector<CuePoint> cues)
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = StickRoot + Relative;
    t.filename = "A.mp3";
    t.title = Relative;
    t.artist = "Artist";
    t.durationSeconds = 200.0;
    t.fileSizeBytes = 1000;
    t.bpm = 120.0;
    t.cues = std::move(cues);
    return t;
}

std::string stickRelative(const std::string &filePath)
{
    return filePath.rfind(StickRoot, 0) == 0 ? filePath.substr(StickRoot.size()) : std::string();
}

std::string lowerKey(const std::string &path)
{
    std::string key = path;
    for (char &c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return key;
}

struct Case
{
    std::string name;
    std::vector<CuePoint> rekordboxBefore;  // what rekordbox had, and has again after the export
    std::vector<CuePoint> engine;           // what Seabass wrote onto rekordbox from Engine
    std::vector<CuePoint> expected;         // the cues on rekordbox after the Sync
};

// Each list's hot cues by pad, and its memory cues by place.
void checkList(const std::string &what, const std::vector<ListedCue> &hotList, const std::vector<ListedCue> &memoryList,
               const std::vector<CuePoint> &expected)
{
    std::map<std::uint32_t, std::vector<std::uint32_t>> onPad;
    for (const ListedCue &cue : hotList) {
        onPad[cue.pad].push_back(cue.timeMs);
    }
    std::map<std::uint32_t, std::vector<std::uint32_t>> want;
    std::vector<std::uint32_t> wantMemory;
    for (const CuePoint &cue : expected) {
        if (cue.kind == CuePoint::Kind::Hot) {
            want[static_cast<std::uint32_t>(cue.hotCueNumber)].push_back(static_cast<std::uint32_t>(cue.positionMs));
        } else {
            wantMemory.push_back(static_cast<std::uint32_t>(cue.positionMs));
        }
    }
    bool onePerPad = true;
    for (const auto &[pad, times] : onPad) {
        onePerPad = onePerPad && times.size() == 1;
    }
    check(onePerPad, what + ": one cue per pad");
    check(onPad == want, what + ": each pad holds what Engine DJ has, or nothing");
    std::vector<std::uint32_t> memoryTimes;
    for (const ListedCue &cue : memoryList) {
        memoryTimes.push_back(cue.timeMs);
    }
    check(memoryTimes == wantMemory, what + ": the memory cues are Engine DJ's");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: rekordbox_cue_drop_list_test <anonymized library dir>\n";
        return 2;
    }
    const fs::path fixtureRoot = fs::path(argv[1]) / "rekordbox";
    const std::string fixtureUtf8 = pathToUtf8(fixtureRoot);
    const AnlzPathIndex fixtureIndex(fixtureUtf8);
    uint32_t trackId = 0;
    std::string analyzePath;
    for (uint32_t id = 1; id < 50000 && trackId == 0; ++id) {
        const auto path = fixtureIndex.pathFor(id);
        if (path && fs::exists(pathFromUtf8(datAnlzPath(fixtureUtf8, *path)))
            && fs::exists(pathFromUtf8(extAnlzPath(fixtureUtf8, *path)))) {
            trackId = id;
            analyzePath = *path;
        }
    }
    if (trackId == 0) {
        std::cerr << "no fixture track with both analysis files\n";
        return 2;
    }

    const fs::path scratch = testing::scratchRoot() / "rekordbox-cue-drop-list";
    fs::remove_all(scratch);
    const fs::path root = scratch / "PIONEER";
    fs::create_directories(root / "rekordbox");
    fs::copy_file(fixtureRoot / "rekordbox" / "export.pdb", root / "rekordbox" / "export.pdb");
    const std::string rootUtf8 = pathToUtf8(root);
    const fs::path datPath = pathFromUtf8(datAnlzPath(rootUtf8, analyzePath));
    const fs::path extPath = pathFromUtf8(extAnlzPath(rootUtf8, analyzePath));
    fs::create_directories(datPath.parent_path());
    fs::copy_file(pathFromUtf8(datAnlzPath(fixtureUtf8, analyzePath)), datPath);
    fs::copy_file(pathFromUtf8(extAnlzPath(fixtureUtf8, analyzePath)), extPath);

    const AnlzPathIndex index(rootUtf8);
    RekordboxCueWriter writer(rootUtf8, &index);
    const std::string id = std::to_string(trackId);

    for (const Case &c : {Case{"a moved pad", {hot(1, 5000), hot(2, 10000)}, {hot(1, 5000), hot(2, 20000)},
                               {hot(1, 5000), hot(2, 20000)}},
                          Case{"a cleared pad", {hot(1, 5000), hot(2, 10000)}, {hot(1, 5000)}, {hot(1, 5000)}},
                          Case{"a memory cue", {hot(1, 5000), memory(60000)}, {hot(1, 5000)}, {hot(1, 5000)}}}) {
        std::cout << c.name << ":\n";
        // The record: rekordbox's cues, then Seabass's write over them.
        RekordboxBaseline record =
            baselineFrom({track("rekordbox", id, c.rekordboxBefore)}, {}, 14204, stickRelative, lowerKey);
        record.marksOwnAdditions = true;
        SeabassWrite write;
        write.pathKey = Key;
        write.cues = c.engine;
        recordSeabassWrites(record, {write}, {});

        // rekordbox's export brings the old cues back.
        writer.writeHotCues(id, c.rekordboxBefore);

        EngineUpdateInput in;
        in.rekordbox = {track("rekordbox", id, c.rekordboxBefore)};
        in.engine = {track("engine", "e1", c.engine)};
        in.baseline = record;
        in.currentSequence = 15132;
        in.enginePdbImportKey = {{"e1", 14204}};
        in.stickRelativeOf = stickRelative;
        in.pathKeyOf = lowerKey;
        in.fileExists = [](const std::string &) { return true; };
        const EngineUpdateProposal plan = EngineUpdatePlanner::plan(in);
        check(plan.cuesToRekordbox.size() == 1 && plan.cuesToEngine.empty() && plan.conflicts.empty(),
              "one write onto rekordbox, nothing else");
        if (plan.cuesToRekordbox.size() != 1) {
            continue;
        }
        writer.writeHotCues(id, plan.cuesToRekordbox[0].plan.cuesToApply);

        const TrackCueLists lists =
            cueListsOf(readCueSections(pathToUtf8(datPath)), readCueSections(pathToUtf8(extPath)), "DAT", "EXT");
        checkList("PCOB", lists.legacyHot, lists.legacyMemory, c.expected);
        checkList("PCO2", lists.modernHot, lists.modernMemory, c.expected);
    }

    fs::remove_all(scratch);
    if (failures > 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all passed\n";
    return 0;
}
