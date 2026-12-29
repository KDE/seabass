// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #234: the inline note's count on Sync Cue Points and on Sync after
// Rekordbox Export: the tracks whose plan used startCuesOverEngine, read
// by the page as one property of its controller.
//
//   sync     with "Ignore cues at 0:00" on (the default), SyncPlanner's
//            plans for two tracks whose rekordbox copy carries a 0:00 hot
//            cue on a pad where Engine holds a real cue carry
//            Reason::StartCueOverEngine; set on the controller's list, its
//            count is 2, and a plan of another reason (EngineOverEmptyPad)
//            is not counted. With the preference off the same pairs are
//            choices, no plan carries the reason, and the count is 0.
//   export   the count is read through the real EngineUpdatePlanner, not a
//            hand-built proposal: a proposal whose cues back onto rekordbox
//            hold one row that both restores a dropped cue and puts
//            Engine's cue over a 0:00 one (one row, reason ExportDropped)
//            and one that only puts Engine's cue over the 0:00 one (reason
//            StartCueOverEngine): the controller's count is 2, read as the
//            QML page reads it, through the property. With "Ignore cues at
//            0:00" off no row writes over a 0:00 cue and the count is 0.

#include <QCoreApplication>

#include <cassert>
#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/matching_policy.hpp"
#include "domain/sync_planning.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/sync_controller.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::domain;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::SyncController;

namespace
{

CuePoint hot(int pad, double positionMs)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = positionMs;
    return cue;
}

CuePoint memory(double positionMs)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = positionMs;
    return cue;
}

Track side(const char *format, const std::string &id, double bpm, std::vector<CuePoint> cues)
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.title = "Song " + id;
    t.artist = "Test";
    t.filename = "song" + id + ".mp3";
    t.filePath = "/stick/Contents/song" + id + ".mp3";
    t.durationSeconds = 300.0;
    t.bpm = bpm;
    t.cues = std::move(cues);
    return t;
}

void testSyncControllerCount()
{
    const auto now = std::chrono::system_clock::now();
    // Two tracks whose rekordbox copy carries a 0:00 hot cue on pad 3 over
    // Engine's real cue there, and one whose only difference is a memory
    // cue at 0:00 (EngineOverEmptyPad, a different reason).
    const std::vector<std::pair<Track, Track>> pairs = {
        {side("rekordbox", "r1", 124.0, {hot(1, 10000.0), hot(3, 0.0)}),
         side("engine", "e1", 124.0, {hot(1, 10000.0), hot(3, 67751.0)})},
        {side("rekordbox", "r2", 124.0, {hot(2, 30000.0), hot(4, 0.0)}),
         side("engine", "e2", 124.0, {hot(2, 30000.0), hot(4, 45000.0)})},
        {side("rekordbox", "r3", 124.0, {hot(1, 10000.0), memory(0.0)}),
         side("engine", "e3", 124.0, {hot(1, 10000.0), hot(3, 67751.0)})},
    };

    MatchingPolicy::reset();  // "Ignore cues at 0:00" on, the default
    assert(MatchingPolicy::ignoreCuesAtStart());
    std::vector<SyncPlan> plans;
    for (const auto &[r, e] : pairs) {
        plans.push_back(SyncPlanner::plan(SyncMatch{r, e}, now, now));
    }
    assert(plans[0].reason == SyncPlan::Reason::StartCueOverEngine);
    assert(plans[1].reason == SyncPlan::Reason::StartCueOverEngine);
    assert(plans[2].reason == SyncPlan::Reason::EngineOverEmptyPad && "a different reason, not counted");

    SyncController controller;
    controller.plansModel()->setAnalysis(plans, {});
    assert(controller.startCueOverEngineCount() == 2 && "two of the three plans used startCuesOverEngine");
    assert(controller.property("startCueOverEngineCount").toInt() == 2 && "the page reads it as a property");
    std::cout << "case (setting on: the controller's count is the plans' StartCueOverEngine count) OK\n";

    // With the preference off a 0:00 cue is a cue like any other: the same
    // pairs are choices, no plan carries the reason, the count is 0.
    MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds, false);
    std::vector<SyncPlan> offPlans;
    for (const auto &[r, e] : pairs) {
        offPlans.push_back(SyncPlanner::plan(SyncMatch{r, e}, now, now));
    }
    for (const auto &plan : offPlans) {
        assert(plan.reason != SyncPlan::Reason::StartCueOverEngine);
    }
    controller.plansModel()->setAnalysis(offPlans, {});
    assert(controller.startCueOverEngineCount() == 0 && "with the preference off nothing counts");
    MatchingPolicy::reset();
    std::cout << "case (setting off: the count is 0) OK\n";
}

// #516: the page's two counted lines come from every plan of the scan, the
// quiet ones too: a track whose rekordbox copy has a hot cue and a loop on
// pad 1 (in step with Engine, so no row), and one with a loop of Engine's
// that finds no free pad. Printing checks.
int testPadCounts()
{
    int failures = 0;
    const auto expect = [&failures](bool ok, const std::string &what) {
        if (!ok) {
            std::cout << "FAILED pad counts: " << what << "\n";
            ++failures;
        }
    };
    const auto loop = [](int pad, double from, double to) {
        CuePoint cue = hot(pad, from);
        cue.isLoop = true;
        cue.loopEndMs = to;
        return cue;
    };
    const auto now = std::chrono::system_clock::now();
    std::vector<CuePoint> full;
    for (int pad = 1; pad <= 8; ++pad) {
        full.push_back(hot(pad, pad * 10000.0));
    }
    std::vector<CuePoint> fullAndLoop = full;
    fullAndLoop.push_back(loop(1, 95000.0, 97000.0));
    std::vector<SyncPlan> plans = {
        SyncPlanner::plan(SyncMatch{side("rekordbox", "r1", 124.0, {hot(1, 10000.0), loop(1, 20000.0, 22000.0)}),
                                    side("engine", "e1", 124.0, {hot(1, 10000.0), loop(1, 20000.0, 22000.0)})},
                          now, now),
        SyncPlanner::plan(SyncMatch{side("rekordbox", "r2", 124.0, full), side("engine", "e2", 124.0, fullAndLoop)}, now,
                          now),
        SyncPlanner::plan(SyncMatch{side("rekordbox", "r3", 124.0, {hot(1, 10000.0)}),
                                    side("engine", "e3", 124.0, {hot(1, 10000.0)})},
                          now, now),
    };
    SyncController controller;
    controller.notePadCounts(plans);
    expect(controller.padPairTrackCount() == 1, "one track with a pair: " + std::to_string(controller.padPairTrackCount()));
    expect(controller.loopsLeftOutTrackCount() == 1,
           "one track with a loop left out: " + std::to_string(controller.loopsLeftOutTrackCount()));
    expect(controller.property("padPairTrackCount").toInt() == controller.padPairTrackCount()
               && controller.property("loopsLeftOutTrackCount").toInt() == controller.loopsLeftOutTrackCount(),
           "the page reads them as properties");
    controller.notePadCounts({});
    expect(controller.padPairTrackCount() == 0 && controller.loopsLeftOutTrackCount() == 0, "a scan of nothing counts 0");
    if (failures == 0) {
        std::cout << "case (#516: pairs and loops left out counted over every plan) OK\n";
    }
    return failures;
}

// The export page's count, planned by the real EngineUpdatePlanner. One
// stick, two tracks: A's export dropped pad 2 (Seabass had synced it, so
// it is restored) and put a 0:00 cue on pad 3 over Engine's real cue there
// -- one write onto rekordbox, reason ExportDropped, that also goes over
// the 0:00 cue; B's export only put the 0:00 cue on pad 3 (reason
// StartCueOverEngine). Only one of the two rows carries the reason, so a
// count of the reason alone reads 1; the count of what the rows' writes do
// is 2.
const std::string kStickRoot = "/stick/";

std::string stickRelativeOf(const std::string &filePath)
{
    return filePath.rfind(kStickRoot, 0) == 0 ? filePath.substr(kStickRoot.size()) : std::string();
}

std::string lowerKeyOf(const std::string &path)
{
    std::string key = path;
    for (char &c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return key;
}

Track worldTrack(const char *format, const std::string &id, const std::string &relative, std::vector<CuePoint> cues)
{
    Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = kStickRoot + relative;
    t.filename = relative.substr(relative.rfind('/') + 1);
    t.title = relative;
    t.artist = "Artist";
    t.durationSeconds = 200.0;
    t.fileSizeBytes = 1000;  // present on the stick
    t.bpm = 120.0;
    t.cues = std::move(cues);
    return t;
}

struct ExportWorld
{
    std::vector<Track> rekordbox;
    std::vector<Track> engine;
    std::map<std::string, std::int64_t> importKey;
};

EngineUpdateProposal runPlanner(const ExportWorld &w, std::optional<RekordboxBaseline> baseline)
{
    EngineUpdateInput in;
    in.rekordbox = w.rekordbox;
    in.engine = w.engine;
    in.baseline = std::move(baseline);
    in.currentSequence = 15132;
    in.enginePdbImportKey = w.importKey;
    in.stickRelativeOf = stickRelativeOf;
    in.pathKeyOf = lowerKeyOf;
    in.fileExists = [](const std::string &) { return true; };
    return EngineUpdatePlanner::plan(in);
}

ExportWorld theExportWorld(RekordboxBaseline &baseOut)
{
    ExportWorld w;
    w.rekordbox = {worldTrack("rekordbox", "1", "Music/A.mp3", {hot(1, 10000), hot(2, 20000), hot(3, 67751)}),
                   worldTrack("rekordbox", "2", "Music/B.mp3", {hot(1, 10000), hot(3, 67751)})};
    w.engine = {worldTrack("engine", "e1", "Music/A.mp3", {hot(1, 10000), hot(2, 20000), hot(3, 67751)}),
                worldTrack("engine", "e2", "Music/B.mp3", {hot(1, 10000), hot(3, 67751)})};
    w.importKey = {{"e1", 14204}, {"e2", 14204}};
    auto base = baselineFrom(w.rekordbox, {}, 14204, stickRelativeOf, lowerKeyOf);
    for (auto &t : base.tracks) {
        for (auto &c : t.cues) {
            c.origin = ValueOrigin::Seabass;
        }
    }
    baseOut = std::move(base);
    // The export: A lost pad 2 and carries a 0:00 cue on pad 3; B only the
    // 0:00 cue on pad 3.
    w.rekordbox[0].cues = {hot(1, 10000), hot(3, 0)};
    w.rekordbox[1].cues = {hot(1, 10000), hot(3, 0)};
    return w;
}

void testExportControllerCount()
{
    RekordboxBaseline base;
    const ExportWorld w = theExportWorld(base);

    MatchingPolicy::reset();  // "Ignore cues at 0:00" on, the default
    assert(MatchingPolicy::ignoreCuesAtStart());
    const EngineUpdateProposal proposal = runPlanner(w, base);
    assert(proposal.cuesToRekordbox.size() == 2 && "one write onto rekordbox per track");
    bool sawRestore = false;
    bool sawStartCue = false;
    for (const auto &row : proposal.cuesToRekordbox) {
        if (row.header.reason == EngineUpdateReason::ExportDropped) {
            sawRestore = true;  // the restore rides with the 0:00 pad in one row
        }
        if (row.header.reason == EngineUpdateReason::StartCueOverEngine) {
            sawStartCue = true;
        }
    }
    assert(sawRestore && sawStartCue && "the reason alone would count only one of the two");

    RekordboxExportSyncController controller;
    controller.rows()->setProposal(proposal, kStickRoot);
    assert(controller.startCueOverEngineCount() == 2
           && "both rows' writes put Engine DJ's cue over a 0:00 cue, whatever the reason says");
    assert(controller.property("startCueOverEngineCount").toInt() == 2 && "the page reads it as a property");
    std::cout << "case (export page: a restore riding with a 0:00 pad is counted too) OK\n";

    // With "Ignore cues at 0:00" off a 0:00 cue is a cue like any other: no
    // row's write goes over one, and the count is 0.
    MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds, false);
    const EngineUpdateProposal offProposal = runPlanner(w, base);
    controller.rows()->setProposal(offProposal, kStickRoot);
    assert(controller.startCueOverEngineCount() == 0 && "with the preference off nothing counts");
    MatchingPolicy::reset();
    std::cout << "case (export page, setting off: the count is 0) OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    std::cout << std::unitbuf;
    const auto scratch = seabass::testing::scratchRoot() / "start_cue_over_engine_count";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);
    testSyncControllerCount();
    testExportControllerCount();
    if (const int failures = testPadCounts(); failures > 0) {
        std::cout << failures << " pad count checks FAILED\n";
        return 1;
    }
    std::cout << "all cases OK\n";
    return 0;
}
