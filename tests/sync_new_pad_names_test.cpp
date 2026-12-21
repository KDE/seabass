// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #335: a pad a Sync creates in rekordbox that rekordbox did not have gets
// Engine's cue name (and colour) with it; a pad rekordbox already has keeps
// its own name.
//
// Both Syncs (Sync Cue Points and Sync after rekordbox Export) stage their
// writes as a SyncPlanChange, so one save of one change is the whole path:
// plan in, writer out, read back through the app's own reader. Both target
// formats are covered, because SyncPlanChange has a branch of its own for
// each: a rekordbox target (export.pdb's rows) and a OneLibrary target
// (exportLibrary.db's rows), whose cue names live in the same analysis
// files the DeviceLibrary rows name.
//
// Three pads on one track, asserted after the save:
//
//   pad P, planted before the save with a name of its own ("KeepMe"): the
//          sync's plan names it differently, as Engine's cue does, and the
//          stored name must survive ("pads rekordbox already has keep their
//          own name")
//   pad Q, new in the target, planned with Engine's name "Drop" and a
//          colour: the write must create it WITH them (the case that was
//          broken)
//   a memory cue new in the target, planned with the name "Mem": same rule
//          for the memory list
//
// The planted pad is written with the app's own writer and read back before
// the sync runs, so "kept its name" is asserted against a name that is
// really in the file, not against an assumption about the fixture.

#include <QString>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

fs::path freshCopy(const std::string &name)
{
    const fs::path scratch = seabass::testing::scratchRoot() / seabass::pathFromUtf8(name);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox";
    const fs::path pioneerRoot = scratch / "PIONEER";
    fs::copy(source, pioneerRoot, fs::copy_options::recursive);
    return pioneerRoot;
}

// The first fixture track that has a hot cue, so the case has a pad to keep
// and a track whose analysis files the writer can take.
std::optional<domain::Track> trackWithHotCue(const fs::path &pioneerRoot)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(pioneerRoot));
    for (const domain::Track &track : reader.readAll()) {
        if (track.filePath.empty() || track.sourceId.empty()) {
            continue;
        }
        for (const domain::CuePoint &cue : track.cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot) {
                return track;
            }
        }
    }
    return std::nullopt;
}

// The first OneLibrary row the fixture offers for a OneLibrary-target
// case, picked by the same questions SyncPlanChange's OneLibrary branch
// asks before it writes: a numeric content id (the branch does stoll on
// it), an analysis file on the stick whose files are writable (a damaged
// one leaves the track alone), at least one hot cue to keep a pad on, and
// no other row of its file naming other analysis files (which the branch
// refuses, as it cannot tell whose cues they hold).
std::optional<domain::Track> oneLibraryRowWithHotCue(const fs::path &pioneerRoot)
{
    namespace ol = infrastructure::onelibrary;
    const std::string root = seabass::pathToUtf8(pioneerRoot);
    if (!ol::OneLibraryCueWriter::existsFor(root)) {
        return std::nullopt;
    }
    ol::OneLibraryReader reader(root, infrastructure::ReadFor::Writing);
    std::vector<domain::Track> rows = reader.readTracks();
    reader.fillCues(rows);
    for (domain::Track &row : rows) {
        if (row.format != "onelibrary" || row.filePath.empty() || row.analysisFile.empty()) {
            continue;
        }
        if (row.sourceId.empty()
            || !std::all_of(row.sourceId.begin(), row.sourceId.end(), [](unsigned char c) { return std::isdigit(c); })) {
            continue;
        }
        const bool hasHot = std::any_of(row.cues.begin(), row.cues.end(), [](const domain::CuePoint &cue) {
            return cue.kind == domain::CuePoint::Kind::Hot;
        });
        if (!hasHot) {
            continue;
        }
        const std::int64_t contentId = std::stoll(row.sourceId);
        // Scoped so the writer is closed before the save opens its own:
        // two instances against one exportLibrary.db is what the staleness
        // guard refuses.
        std::vector<std::int64_t> namingOther;
        std::vector<std::int64_t> sharing;
        bool lookedUp = false;
        infrastructure::rekordbox::CueFileState fileState = infrastructure::rekordbox::CueFileState::Unreadable;
        {
            ol::OneLibraryCueWriter writer(root);
            try {
                sharing = writer.contentIdsWithAnalysisOf(contentId, &namingOther);
                lookedUp = true;
            } catch (const std::exception &) {
                continue;
            }
            fileState = infrastructure::rekordbox::cueFilesState(writer.cueFilesForContent(contentId));
        }
        if (!lookedUp || !namingOther.empty()
            || std::find(sharing.begin(), sharing.end(), contentId) == sharing.end()
            || fileState != infrastructure::rekordbox::CueFileState::Writable) {
            continue;
        }
        return row;
    }
    return std::nullopt;
}

// A hot cue pad number 1-8 the track does not hold.
int freePad(const domain::Track &track)
{
    for (int pad = 1; pad <= 8; ++pad) {
        const bool used = std::any_of(track.cues.begin(), track.cues.end(), [&](const domain::CuePoint &cue) {
            return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad;
        });
        if (!used) {
            return pad;
        }
    }
    return 0;
}

// A position at least a second clear of every cue the track holds, so no
// existing memory cue can be read as the same cue.
double clearPosition(const domain::Track &track)
{
    double farthest = 0.0;
    for (const domain::CuePoint &cue : track.cues) {
        farthest = std::max(farthest, cue.positionMs);
        if (cue.isLoop) {
            farthest = std::max(farthest, cue.loopEndMs);
        }
    }
    return farthest + 1000.0;
}

const domain::CuePoint *findHotCue(const std::vector<domain::CuePoint> &cues, int pad)
{
    for (const domain::CuePoint &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
            return &cue;
        }
    }
    return nullptr;
}

const domain::CuePoint *findMemoryNear(const std::vector<domain::CuePoint> &cues, double positionMs)
{
    for (const domain::CuePoint &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Memory && std::abs(cue.positionMs - positionMs) <= 2.0) {
            return &cue;
        }
    }
    return nullptr;
}

std::vector<domain::CuePoint> cuesOfTrack(const fs::path &pioneerRoot, const std::string &sourceId)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(pioneerRoot));
    for (domain::Track &track : reader.readAll()) {
        if (track.sourceId == sourceId) {
            return track.cues;
        }
    }
    return {};
}

// The OneLibrary row's cues as its analysis file holds them, read through
// the app's own reader, past every cache (ReadFor::Writing reads the live
// database and the live files).
std::vector<domain::CuePoint> cuesOfOneLibraryRow(const fs::path &pioneerRoot, const std::string &contentId)
{
    infrastructure::onelibrary::OneLibraryReader reader(seabass::pathToUtf8(pioneerRoot),
                                                         infrastructure::ReadFor::Writing);
    std::vector<domain::Track> rows = reader.readTracks();
    reader.fillCues(rows);
    for (const domain::Track &row : rows) {
        if (row.sourceId == contentId) {
            return row.cues;
        }
    }
    return {};
}

// The target row's cues as its own catalog holds them now: the rekordbox
// reader for a DeviceLibrary row, the OneLibrary reader (its analysis
// file, past every cache) for a Device Library Plus row.
std::vector<domain::CuePoint> cuesOfTarget(const fs::path &pioneerRoot, const domain::Track &target)
{
    if (target.format == "onelibrary") {
        return cuesOfOneLibraryRow(pioneerRoot, target.sourceId);
    }
    return cuesOfTrack(pioneerRoot, target.sourceId);
}

// Plants the named pad into the target's cue storage with the app's own
// writer: the DeviceLibrary row's analysis files by track id, the
// OneLibrary row's by the analysis file it names.
void plantInTarget(const fs::path &pioneerRoot, const domain::Track &target,
                   const std::vector<domain::CuePoint> &planted)
{
    infrastructure::rekordbox::RekordboxCueWriter writer(seabass::pathToUtf8(pioneerRoot));
    writer.setWritesCueNames(true);
    if (target.format == "onelibrary") {
        writer.writeCuesToAnalysisFile(target.analysisFile, planted);
    } else {
        writer.writeHotCues(target.sourceId, planted);
    }
}

SaveLoopResult syncOnto(const fs::path &pioneerRoot, const domain::Track &target,
                        const std::vector<domain::CuePoint> &cuesToApply)
{
    domain::SyncPlan plan;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.match.trackB = target;
    // The source is read for its name in the log line and nothing else.
    plan.match.trackA = target;
    plan.match.trackA.format = "engine";
    plan.cuesToApply = cuesToApply;

    auto change = std::make_shared<SyncPlanChange>(seabass::gui::pathToQString(pioneerRoot), QString(), plan, 1);

    auto &noProgress = application::NullProgressReporter::instance();
    CancellationToken token;
    SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneerRoot), {});
    std::vector<std::shared_ptr<PendingChange>> changes = {change};
    return runSaveLoop(changes, ctx);
}

// The plan both cases hand the sync, as SyncPlanner makes it for Engine's
// cues onto the target: the pad the target already has, named as Engine's
// cue is (the name must NOT go over the stored one), plus a new pad and a
// new memory cue, both with Engine's names and colours.
std::vector<domain::CuePoint> plannedCues(const fs::path &pioneerRoot, domain::Track &target, int keepPad, int secondFree,
                                          double newPos, double memPos)
{
    target.cues = cuesOfTarget(pioneerRoot, target);
    std::vector<domain::CuePoint> cuesToApply = target.cues;
    for (domain::CuePoint &cue : cuesToApply) {
        if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == keepPad) {
            cue.comment = "EngineName";
            cue.color.clear();  // Engine has no colour of its own here
        }
    }
    domain::CuePoint newPad;
    newPad.kind = domain::CuePoint::Kind::Hot;
    newPad.hotCueNumber = secondFree;
    newPad.positionMs = newPos;
    newPad.color = "#0000FF";
    newPad.comment = "Drop";
    cuesToApply.push_back(newPad);
    domain::CuePoint newMemory;
    newMemory.kind = domain::CuePoint::Kind::Memory;
    newMemory.positionMs = memPos;
    newMemory.color = "#00FF00";
    newMemory.comment = "Mem";
    cuesToApply.push_back(newMemory);
    return cuesToApply;
}

// Every check prints and returns non-zero on failure: an assert() here
// would be a no-op in a RelWithDebInfo build and the test would pass
// without having checked anything.
int checkSyncResult(const SaveLoopResult &result)
{
    if (!result.error.isEmpty()) {
        std::cerr << "the sync failed: " << result.error.toStdString() << "\n";
        return 1;
    }
    if (result.appliedIds.size() != 1) {
        std::cerr << "the sync applied " << result.appliedIds.size() << " change(s), expected 1\n";
        return 1;
    }
    return 0;
}

// What both cases assert after the save, on the cues read back through the
// app's own reader: the pad the target held keeps its own planted name, the
// pad new in the target was created with Engine's name and colour (#335),
// and so was the new memory cue.
int checkWrittenPads(const std::vector<domain::CuePoint> &after, int keepPad, int secondFree, double memPos)
{
    const domain::CuePoint *kept = findHotCue(after, keepPad);
    if (!kept || kept->comment != "KeepMe") {
        std::cerr << "pad " << keepPad << " lost its own name: it reads \""
                  << (kept ? kept->comment : std::string("<gone>")) << "\"\n";
        return 1;
    }

    const domain::CuePoint *created = findHotCue(after, secondFree);
    if (!created) {
        std::cerr << "the sync did not create pad " << secondFree << " at all\n";
        return 1;
    }
    if (created->comment != "Drop") {
        std::cerr << "pad " << secondFree << " new in the target reads name \"" << created->comment
                  << "\" instead of Engine's \"Drop\" (#335)\n";
        return 1;
    }
    if (created->color != "#0000FF") {
        std::cerr << "pad " << secondFree << " new in the target reads colour \"" << created->color
                  << "\" instead of Engine's \"#0000FF\"\n";
        return 1;
    }

    const domain::CuePoint *memory = findMemoryNear(after, memPos);
    if (!memory) {
        std::cerr << "the sync did not create the memory cue at " << memPos << " ms at all\n";
        return 1;
    }
    if (memory->comment != "Mem") {
        std::cerr << "the memory cue new in the target reads name \"" << memory->comment
                  << "\" instead of Engine's \"Mem\" (#335)\n";
        return 1;
    }
    return 0;
}

// The pads' numbers and positions both cases use: one pad to plant with a
// name of its own, one free for the new pad, all clear of the track's own
// cues.
int padPlanOf(const domain::Track &target, int &keepPad, int &secondFree, double &keepPos, double &newPos, double &memPos)
{
    keepPad = freePad(target);
    secondFree = [&] {
        domain::Track t = target;
        t.cues.push_back(domain::CuePoint{domain::CuePoint::Kind::Hot, keepPad, 0.0, {}, {}, false, 0.0});
        return freePad(t);
    }();
    if (!keepPad || !secondFree) {
        std::cerr << "the fixture track holds every pad 1-8, so this case has no free pad\n";
        return 1;
    }
    keepPos = clearPosition(target);
    newPos = keepPos + 1000.0;
    memPos = newPos + 1000.0;
    return 0;
}

// Plants pad `keepPad` at `keepPos` with the name "KeepMe" in the target's
// cue storage, with the app's own writer, and checks the name is really in
// the file before the sync runs, so the case asserts against a name that is
// there, not against an assumption about the fixture.
int plantNamedPad(const fs::path &root, const domain::Track &target, int keepPad, double keepPos)
{
    std::vector<domain::CuePoint> planted = cuesOfTarget(root, target);
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = keepPad;
    cue.positionMs = keepPos;
    cue.color = "#FF0000";
    cue.comment = "KeepMe";
    planted.push_back(cue);
    plantInTarget(root, target, planted);
    const std::vector<domain::CuePoint> now = cuesOfTarget(root, target);
    const domain::CuePoint *plantedCue = findHotCue(now, keepPad);
    if (!plantedCue || plantedCue->comment != "KeepMe") {
        std::cerr << "planting the named pad did not leave the name in the file, so the case would assert "
                     "about nothing\n";
        return 1;
    }
    return 0;
}

// The rekordbox-target case: the fixture's DeviceLibrary row, synced onto
// through SyncPlanChange's rekordbox branch.
int rekordboxTargetCase()
{
    const fs::path root = freshCopy("seabass_sync_new_pad_names");
    const auto target = trackWithHotCue(root);
    if (!target) {
        std::cerr << "the fixture offers no rekordbox track with a hot cue\n";
        return 1;
    }
    int keepPad = 0, secondFree = 0;
    double keepPos = 0.0, newPos = 0.0, memPos = 0.0;
    if (padPlanOf(*target, keepPad, secondFree, keepPos, newPos, memPos) != 0) {
        return 1;
    }
    if (plantNamedPad(root, *target, keepPad, keepPos) != 0) {
        return 1;
    }

    domain::Track withPad = *target;
    const std::vector<domain::CuePoint> cuesToApply =
        plannedCues(root, withPad, keepPad, secondFree, newPos, memPos);

    const SaveLoopResult result = syncOnto(root, withPad, cuesToApply);
    if (int failed = checkSyncResult(result)) {
        return failed;
    }

    const std::vector<domain::CuePoint> after = cuesOfTrack(root, target->sourceId);
    if (int failed = checkWrittenPads(after, keepPad, secondFree, memPos)) {
        return failed;
    }

    std::cout << "  rekordbox target: pad new in rekordbox created with Engine's name and colour; "
                 "pad rekordbox had keeps its own OK\n";
    std::error_code ec;
    fs::remove_all(root.parent_path(), ec);
    return 0;
}

// The OneLibrary-target case: a Device Library Plus row of the same
// fixture, synced onto through SyncPlanChange's OneLibrary branch, whose
// write is scoped by its NamesForNewCues guard. The names a player shows
// are the analysis file's, so that is what is read back.
int oneLibraryTargetCase()
{
    const fs::path root = freshCopy("seabass_sync_new_pad_names_onelibrary");
    const auto target = oneLibraryRowWithHotCue(root);
    if (!target) {
        std::cerr << "the fixture offers no OneLibrary row with a writable analysis file, a hot cue, and no "
                     "other row of its file naming other analysis files\n";
        return 1;
    }
    int keepPad = 0, secondFree = 0;
    double keepPos = 0.0, newPos = 0.0, memPos = 0.0;
    if (padPlanOf(*target, keepPad, secondFree, keepPos, newPos, memPos) != 0) {
        return 1;
    }
    if (plantNamedPad(root, *target, keepPad, keepPos) != 0) {
        return 1;
    }

    domain::Track withPad = *target;
    const std::vector<domain::CuePoint> cuesToApply =
        plannedCues(root, withPad, keepPad, secondFree, newPos, memPos);

    const SaveLoopResult result = syncOnto(root, withPad, cuesToApply);
    if (int failed = checkSyncResult(result)) {
        return failed;
    }

    const std::vector<domain::CuePoint> after = cuesOfOneLibraryRow(root, target->sourceId);
    if (int failed = checkWrittenPads(after, keepPad, secondFree, memPos)) {
        return failed;
    }

    std::cout << "  OneLibrary target: pad new in the analysis files created with Engine's name and colour; "
                 "pad the row had keeps its own OK\n";
    std::error_code ec;
    fs::remove_all(root.parent_path(), ec);
    return 0;
}

}  // namespace

int main()
{
    int failures = 0;
    failures += rekordboxTargetCase();
    failures += oneLibraryTargetCase();
    if (failures != 0) {
        std::cerr << failures << " case(s) failed\n";
        return 1;
    }
    std::cout << "sync_new_pad_names_test: ok\n";
    return 0;
}
