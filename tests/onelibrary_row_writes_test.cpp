// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The cue writes of each change, on a stick where one audio file has more
// than one OneLibrary row and the rows name different analysis files.
//
// An export can list one file under two OneLibrary rows, and the rows can
// name different analysis files: one DeviceLibrary's, one a copy of its
// own holding cues of its own. A write meant for one row's cues must not
// go into another row's file. Each case builds that state on a scratch
// copy of tests/fixtures/cue-offsets (the OneLibrary row of rekordbox's
// row 102 and a second row for the same file naming a copy of the files,
// whose first cue only it has, 4 s later), runs one change through the
// save loop, and reads every analysis file and cue table back.
//
// One ctest per case: the case is the first argument.

#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/library_consistency.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/local_restore.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/merge_cues_change.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/onelibrary_cue_writer_adapter.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"

#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;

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

std::string describe(const std::vector<CuePoint> &cues)
{
    std::string out = "[";
    for (const CuePoint &cue : cues) {
        out += std::string(cue.kind == CuePoint::Kind::Hot ? " hot " + std::to_string(cue.hotCueNumber) : " memory") + "@"
            + std::to_string(cue.positionMs) + (cue.isLoop ? "(loop)" : "");
    }
    return out + " ]";
}

// The same cues, each within a millisecond, in any order: the cue table
// keeps microseconds, the analysis file milliseconds.
bool sameCues(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    std::vector<bool> used(b.size(), false);
    for (const CuePoint &cue : a) {
        bool found = false;
        for (std::size_t i = 0; i < b.size() && !found; ++i) {
            if (!used[i] && b[i].kind == cue.kind && b[i].hotCueNumber == cue.hotCueNumber && b[i].isLoop == cue.isLoop
                && std::abs(b[i].positionMs - cue.positionMs) < 1.0) {
                used[i] = true;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

std::vector<CuePoint> hotOnly(const std::vector<CuePoint> &cues)
{
    std::vector<CuePoint> hot;
    std::copy_if(cues.begin(), cues.end(), std::back_inserter(hot),
                 [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Hot && !cue.isLoop; });
    return hot;
}

CuePoint padEight()
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = 8;
    cue.positionMs = 45000.0;
    cue.color = "#FF0000";
    return cue;
}

std::vector<CuePoint> with(std::vector<CuePoint> cues, const CuePoint &added)
{
    cues.push_back(added);
    return cues;
}

bool holdsPadEight(const std::vector<CuePoint> &cues)
{
    return std::any_of(cues.begin(), cues.end(), [](const CuePoint &cue) {
        return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 8 && std::abs(cue.positionMs - 45000.0) < 1.0;
    });
}

// A stick copy and what a case reads back from it.
struct Stick
{
    fs::path root;
    std::string str() const { return pathToUtf8(root); }
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    QString pioneerQ() const { return pathToQString(root / "PIONEER"); }
    QString engineQ() const { return pathToQString(root / "Engine Library"); }

    std::vector<CuePoint> device(const std::string &id = "102") const
    {
        const auto row = testing::deviceLibraryRowWithCues(str(), id);
        return row ? row->cues : std::vector<CuePoint>{};
    }
    std::optional<Track> oneLibraryRow(const std::string &contentId) const
    {
        return testing::oneLibraryRowWithCues(str(), contentId);
    }
    std::vector<CuePoint> file(const std::string &contentId) const
    {
        const auto row = oneLibraryRow(contentId);
        return row ? row->cues : std::vector<CuePoint>{};
    }
    std::vector<CuePoint> table(const std::string &contentId) const
    {
        std::vector<CuePoint> cues;
        infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer());
        for (const domain::CueTableEntry &entry : writer.cueTableOf(std::stoll(contentId))) {
            if (entry.understood()) {
                cues.push_back(entry.cue);
            }
        }
        return cues;
    }
};

Stick freshStick(const std::string &name)
{
    Stick stick{testing::scratchRoot() / ("seabass_onelibrary_row_writes_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root.parent_path());
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "cue-offsets" / "stick", stick.root,
             fs::copy_options::recursive);
    return stick;
}

// rekordbox's row 102, the OneLibrary row naming its analysis files
// ("shared") and a second OneLibrary row for the same file naming a copy
// of its own ("own"), whose first cue only it has, 4 s later.
struct TwoRows
{
    Stick stick;
    std::string shared;
    std::string own;
    std::vector<CuePoint> device;
    std::vector<CuePoint> ownFile;
    std::vector<CuePoint> ownTable;
    std::vector<CuePoint> sharedTable;
};

std::optional<TwoRows> twoRows(const std::string &name)
{
    TwoRows t{freshStick(name), {}, {}, {}, {}, {}, {}};
    const auto rows = testing::giveOneLibraryItsOwnAnalysis(t.stick.str(), "102", true);
    if (!rows || rows->shared.empty() || rows->own.empty()) {
        std::cerr << "the fixture's row 102 did not get a second OneLibrary row of its own\n";
        return std::nullopt;
    }
    t.shared = rows->shared;
    t.own = rows->own;
    if (!testing::moveOneLibraryCue(t.stick.str(), t.own, 0, 4000)) {
        std::cerr << "the second row's first cue could not be moved\n";
        return std::nullopt;
    }
    t.device = t.stick.device();
    t.ownFile = t.stick.file(t.own);
    t.ownTable = t.stick.table(t.own);
    t.sharedTable = t.stick.table(t.shared);
    if (t.device.size() < 2 || sameCues(t.device, t.ownFile) || !sameCues(t.stick.file(t.shared), t.device)
        || t.ownTable.empty() || t.sharedTable.empty()) {
        std::cerr << "the two rows are not in the state the cases need: device " << describe(t.device) << " own "
                  << describe(t.ownFile) << "\n";
        return std::nullopt;
    }
    return t;
}

SaveLoopResult save(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes)
{
    // The catalog cache is the app's, for the whole process: each case
    // reads its own stick copy afresh.
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerQ(), stick.engineQ());
    SaveLoopResult result = runSaveLoop(changes, ctx);
    if (!result.error.isEmpty()) {
        std::cerr << "save: " << result.error.toStdString() << "\n";
    }
    return result;
}

void ownRowAsItWas(const TwoRows &t, const std::string &what)
{
    check(sameCues(t.stick.file(t.own), t.ownFile),
          what + ": the row with files of its own keeps its file: " + describe(t.stick.file(t.own)) + " against "
              + describe(t.ownFile));
    check(sameCues(t.stick.table(t.own), t.ownTable), what + ": and its cue table: " + describe(t.stick.table(t.own)));
}

void deviceAsItWas(const TwoRows &t, const std::string &what)
{
    check(sameCues(t.stick.device(), t.device),
          what + ": DeviceLibrary's file is as it was: " + describe(t.stick.device()) + " against " + describe(t.device));
    check(sameCues(t.stick.table(t.shared), t.sharedTable),
          what + ": and the shared row's cue table: " + describe(t.stick.table(t.shared)));
}

// The DeviceLibrary change wrote `expected` into its file and the shared
// row's cue table, and left the other row alone.
void mirroredOnlyIntoTheSharedRow(const TwoRows &t, const std::vector<CuePoint> &expected, const std::string &what)
{
    check(sameCues(t.stick.device(), expected), what + ": DeviceLibrary's file: " + describe(t.stick.device()));
    check(sameCues(hotOnly(t.stick.table(t.shared)), hotOnly(expected)),
          what + ": the shared row's cue table follows it: " + describe(t.stick.table(t.shared)));
    ownRowAsItWas(t, what);
}

Track ownRow(const TwoRows &t)
{
    return *t.stick.oneLibraryRow(t.own);
}

Track deviceRow(const TwoRows &t)
{
    return *testing::deviceLibraryRowWithCues(t.stick.str(), "102");
}

Track engineSource()
{
    Track engine;
    engine.format = "engine";
    engine.sourceId = "1";
    engine.title = "the Engine row";
    return engine;
}

// ---- the cases -----------------------------------------------------------

void removeJunkMirror()
{
    auto t = twoRows("remove_junk_mirror");
    if (!t) return ++failures, void();
    const Track device = deviceRow(*t);
    const CuePoint gone = hotOnly(device.cues).front();
    std::vector<CuePoint> expected;
    for (const CuePoint &cue : device.cues) {
        if (!(cue.kind == gone.kind && cue.hotCueNumber == gone.hotCueNumber && cue.positionMs == gone.positionMs)) {
            expected.push_back(cue);
        }
    }
    const auto result = save(t->stick, {std::make_shared<RemoveJunkCueChange>(t->stick.pioneerQ(), device,
                                                                                std::vector<CuePoint>{gone})});
    check(result.error.isEmpty(), "the removal saves");
    mirroredOnlyIntoTheSharedRow(*t, expected, "Remove Junk Cues on DeviceLibrary's row");
}

void removeJunkOwnRow()
{
    auto t = twoRows("remove_junk_own");
    if (!t) return ++failures, void();
    const Track own = ownRow(*t);
    const CuePoint gone = hotOnly(own.cues).back();
    std::vector<CuePoint> expected;
    for (const CuePoint &cue : own.cues) {
        if (!(cue.kind == gone.kind && cue.hotCueNumber == gone.hotCueNumber && cue.positionMs == gone.positionMs)) {
            expected.push_back(cue);
        }
    }
    const auto result =
        save(t->stick, {std::make_shared<RemoveJunkCueChange>(t->stick.pioneerQ(), own, std::vector<CuePoint>{gone})});
    check(result.error.isEmpty(), "the removal saves");
    check(sameCues(t->stick.file(t->own), expected), "the row's own file lost the cue: " + describe(t->stick.file(t->own)));
    check(sameCues(hotOnly(t->stick.table(t->own)), hotOnly(expected)), "and its cue table");
    deviceAsItWas(*t, "Remove Junk Cues on the OneLibrary row with files of its own");
}

std::shared_ptr<AddCueChange> addPadEight(const TwoRows &t, const QString &format, const std::string &sourceId)
{
    const CuePoint cue = padEight();
    return std::make_shared<AddCueChange>(format, t.stick.pioneerQ(), QString::fromStdString(sourceId), cue.positionMs,
                                          QStringLiteral("hot"), cue.hotCueNumber, QString::fromStdString(cue.color),
                                          QString(), false, 0.0, QStringLiteral("102"));
}

void addCueMirror()
{
    auto t = twoRows("add_cue_mirror");
    if (!t) return ++failures, void();
    const auto result = save(t->stick, {addPadEight(*t, QStringLiteral("rekordbox"), "102")});
    check(result.error.isEmpty(), "the cue saves");
    mirroredOnlyIntoTheSharedRow(*t, with(t->device, padEight()), "Add Cue on DeviceLibrary's row");
}

void addCueOwnRow()
{
    auto t = twoRows("add_cue_own");
    if (!t) return ++failures, void();
    const auto result = save(t->stick, {addPadEight(*t, QStringLiteral("onelibrary"), t->own)});
    check(result.error.isEmpty(), "the cue saves");
    check(sameCues(t->stick.file(t->own), with(t->ownFile, padEight())),
          "the row's own file has the cue and its own cues: " + describe(t->stick.file(t->own)));
    check(holdsPadEight(t->stick.table(t->own)), "and its cue table has it");
    deviceAsItWas(*t, "Add Cue on the OneLibrary row with files of its own");
}

void repairOwnRow()
{
    auto t = twoRows("repair_own");
    if (!t) return ++failures, void();
    domain::LibraryConsistencyIssue issue;
    issue.survivor = ownRow(*t);
    issue.survivorCues = with(t->ownFile, padEight());
    const auto result = save(t->stick, {std::make_shared<RepairIssueChange>(t->stick.pioneerQ(), issue, 1)});
    check(result.error.isEmpty(), "the repair saves");
    check(sameCues(t->stick.file(t->own), issue.survivorCues), "the survivor's own file: " + describe(t->stick.file(t->own)));
    deviceAsItWas(*t, "Library Health's repair onto the OneLibrary row with files of its own");
}

void mergeCuesMirror()
{
    // Restore from the local cue backup on DeviceLibrary's row: one of the
    // changes that mirror through change_helpers.
    auto t = twoRows("merge_cues_mirror");
    if (!t) return ++failures, void();
    domain::RestoreCandidate candidate;
    candidate.stickTrack = deviceRow(*t);
    candidate.localTrack = candidate.stickTrack;
    candidate.mergedCues = with(t->device, padEight());
    const auto result =
        save(t->stick, {std::make_shared<MergeCuesChange>(QStringLiteral("rekordbox"), t->stick.pioneerQ(), candidate)});
    check(result.error.isEmpty(), "the restore saves");
    mirroredOnlyIntoTheSharedRow(*t, candidate.mergedCues, "Restore Cues on DeviceLibrary's row");
}

void adapterOwnRow()
{
    auto t = twoRows("adapter_own");
    if (!t) return ++failures, void();
    const Track own = ownRow(*t);
    OneLibraryCueWriterAdapter adapter(t->stick.pioneer(), {{t->own, own.filePath}});
    adapter.writeHotCues(t->own, with(t->ownFile, padEight()));
    check(sameCues(t->stick.file(t->own), with(t->ownFile, padEight())),
          "the row's own file: " + describe(t->stick.file(t->own)));
    deviceAsItWas(*t, "the OneLibrary cue adapter on the row with files of its own");
}

void repairDeviceLibrarySurvivor()
{
    auto t = twoRows("repair_device");
    if (!t) return ++failures, void();
    domain::LibraryConsistencyIssue issue;
    issue.survivor = deviceRow(*t);
    issue.survivorCues = with(t->device, padEight());
    const auto result = save(t->stick, {std::make_shared<RepairIssueChange>(t->stick.pioneerQ(), issue, 1)});
    check(result.error.isEmpty(), "the repair saves");
    mirroredOnlyIntoTheSharedRow(*t, issue.survivorCues, "Library Health's repair onto DeviceLibrary's row");
}

void restoreMetadataDeviceLibrary()
{
    auto t = twoRows("restore_metadata_device");
    if (!t) return ++failures, void();
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = deviceRow(*t);
    proposal.cues = with(t->device, padEight());
    proposal.cuesOffered = true;
    const auto result = save(t->stick, {std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"),
                                                                                 t->stick.pioneerQ(), QStringLiteral("102"),
                                                                                 proposal, 1)});
    check(result.error.isEmpty(), "the restore saves");
    mirroredOnlyIntoTheSharedRow(*t, proposal.cues, "Restore Metadata onto DeviceLibrary's row");
}

// A byte for byte copy of 102's audio file in a folder of its own as a
// second DeviceLibrary row, with no cues and no OneLibrary row: a copy
// Clean Up removes. Read back as the reader gives it.
std::optional<Track> deviceLibraryCopyOf102(const TwoRows &t)
{
    namespace rb = infrastructure::rekordbox;
    const Track device = deviceRow(t);
    const fs::path audio = pathFromUtf8(device.filePath);
    const fs::path copy = audio.parent_path() / "removed copy" / audio.filename();
    fs::create_directories(copy.parent_path());
    fs::copy_file(audio, copy, fs::copy_options::overwrite_existing);
    std::uint32_t id = 0;
    {
        rb::PdbRowWriter rows(pathToUtf8(t.stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
        rb::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/" + pathToGenericUtf8(fs::relative(copy, t.stick.root));
        row.title = device.title.empty() ? pathToUtf8(audio.stem()) : device.title;
        row.durationSeconds = static_cast<int>(std::lround(device.durationSeconds));
        row.sampleRateHz = 44100;
        row.date = "2026-11-28";
        id = rows.addTrack(row);
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    return testing::deviceLibraryRowWithCues(t.stick.str(), std::to_string(id));
}

void cleanUpSurvivorMirror()
{
    auto t = twoRows("cleanup_survivor");
    if (!t) return ++failures, void();
    const auto doomed = deviceLibraryCopyOf102(*t);
    if (!doomed) return ++failures, void();
    domain::DuplicateCleanupPlan plan;
    plan.survivor = deviceRow(*t);
    plan.toRemove = {*doomed};
    plan.group.tracks = {plan.survivor, *doomed};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = with(t->device, padEight());
    const auto result =
        save(t->stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), t->stick.pioneerQ(), plan, 1)});
    check(result.error.isEmpty(), "the clean up saves");
    mirroredOnlyIntoTheSharedRow(*t, plan.mergedCuesForSurvivor, "Clean Up's survivor, DeviceLibrary's row");
}

std::shared_ptr<SyncPlanChange> syncOnto(const TwoRows &t, const Track &target, const std::vector<CuePoint> &cues)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::Conflict;
    plan.match.trackA = engineSource();
    plan.match.trackB = target;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.cuesToApply = cues;
    return std::make_shared<SyncPlanChange>(t.stick.pioneerQ(), t.stick.engineQ(), plan, 1);
}

// Sync cannot know which of the rows the cues belong to: it writes
// nothing for the track and says so.
void leftAloneBySync(const TwoRows &t, const SaveLoopResult &result, const std::string &what)
{
    check(result.error.isEmpty(), what + ": the save does not fail");
    check(result.skippedIds.size() == 1 && result.leftAloneIds.size() == 1,
          what + ": the track is left alone (skipped, still to do)");
    check(!result.notes.isEmpty() && result.notes.front().contains(QStringLiteral("cannot tell")),
          what + ": and the summary says why: " + result.notes.join(QStringLiteral(" | ")).toStdString());
    deviceAsItWas(t, what);
    ownRowAsItWas(t, what);
}

void syncOntoDeviceLibrary()
{
    auto t = twoRows("sync_device");
    if (!t) return ++failures, void();
    const auto result = save(t->stick, {syncOnto(*t, deviceRow(*t), with(t->device, padEight()))});
    leftAloneBySync(*t, result, "Sync onto DeviceLibrary's row");
}

void syncOntoOwnRow()
{
    auto t = twoRows("sync_own");
    if (!t) return ++failures, void();
    const auto result = save(t->stick, {syncOnto(*t, ownRow(*t), with(t->ownFile, padEight()))});
    leftAloneBySync(*t, result, "Sync onto the OneLibrary row with files of its own");
}

// A file only OneLibrary lists, under two rows naming different analysis
// files, as the planner pairs it with Engine (no DeviceLibrary row speaks
// for it): Sync onto either row cannot tell whether the cues belong to the
// other, and leaves the track alone.
void syncOntoOneLibraryOnlyFile()
{
    auto t = twoRows("sync_onelibrary_only");
    if (!t) return ++failures, void();
    const Track device = deviceRow(*t);
    const fs::path audio = pathFromUtf8(device.filePath);
    const fs::path only = audio.parent_path() / "onelibrary only" / audio.filename();
    fs::create_directories(only.parent_path());
    fs::copy_file(audio, only, fs::copy_options::overwrite_existing);
    const std::string onStick = "/" + pathToGenericUtf8(fs::relative(only, t->stick.root));
    // Both rows of the new file: copies of the two rows of 102, so one
    // names DeviceLibrary's analysis file of 102 and one the copy, and no
    // DeviceLibrary row lists the file itself.
    const std::string a = testing::copyOneLibraryRow(t->stick.str(), t->shared);
    const std::string b = testing::copyOneLibraryRow(t->stick.str(), t->own);
    testing::execOnOneLibrary(t->stick.str(), "UPDATE content SET path = '" + onStick + "' WHERE content_id IN (" + a + ", " + b + ")");
    const std::vector<CuePoint> aFile = t->stick.file(a);
    const std::vector<CuePoint> bFile = t->stick.file(b);
    check(!sameCues(aFile, bFile), "the two rows of the file hold different cues");
    const auto result = save(t->stick, {syncOnto(*t, *t->stick.oneLibraryRow(b), with(bFile, padEight()))});
    check(result.error.isEmpty() && result.leftAloneIds.size() == 1, "the sync is left alone");
    check(sameCues(t->stick.file(a), aFile) && sameCues(t->stick.file(b), bFile), "both rows' files as they were");
    deviceAsItWas(*t, "Sync onto a OneLibrary-only file under two rows");
    ownRowAsItWas(*t, "Sync onto a OneLibrary-only file under two rows");
}

// Two OneLibrary rows of one file naming one analysis file of their own,
// no other row: Sync knows, and writes the file and both tables.
void syncOntoTwinRows()
{
    Stick stick = freshStick("sync_twins");
    const auto first = testing::giveOneLibraryItsOwnAnalysis(stick.str(), "102", false);
    if (!first) return ++failures, void();
    const auto second = testing::addOneLibraryRowSharingItsFile(stick.str(), first->own);
    if (!second) return ++failures, void();
    const std::vector<CuePoint> device = stick.device();
    const std::vector<CuePoint> before = stick.file(first->own);
    TwoRows t{stick, *second, first->own, device, before, {}, {}};
    const auto result = save(stick, {syncOnto(t, *stick.oneLibraryRow(first->own), with(before, padEight()))});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the sync saves");
    check(sameCues(stick.file(first->own), with(before, padEight())), "the shared own file: " + describe(stick.file(first->own)));
    check(holdsPadEight(stick.table(first->own)) && holdsPadEight(stick.table(*second)), "both rows' cue tables");
    check(sameCues(stick.device(), device), "DeviceLibrary's file is not touched");
}

// ---- Align Cue Points' group, which the helper now builds -----------------

// A listed row whose file path the reader could not give: the change
// writes the row it listed, and the save does not fail over it.
void alignRowWithoutPath()
{
    auto t = twoRows("align_no_path");
    if (!t) return ++failures, void();
    Track own = ownRow(*t);
    own.filePath.clear();
    std::vector<CuePoint> aligned = own.cues;
    aligned.front().positionMs += 3.0;
    const auto result = save(t->stick, {std::make_shared<AlignCuesChange>(t->stick.pioneerQ(), own, aligned, 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "aligning a row with no file path saves");
    check(sameCues(t->stick.file(t->own), aligned), "the row's own file is aligned: " + describe(t->stick.file(t->own)));
    deviceAsItWas(*t, "Align on a OneLibrary row with no file path");
}

// Two rows naming one analysis file, their paths in two spellings of one
// file (FAT32 does not tell case apart): the page lists them once, and
// the save writes both cue tables.
void alignTwinsInTwoSpellings()
{
    Stick stick = freshStick("align_spellings");
    const auto first = testing::giveOneLibraryItsOwnAnalysis(stick.str(), "102", false);
    if (!first) return ++failures, void();
    const auto second = testing::addOneLibraryRowSharingItsFile(stick.str(), first->own);
    if (!second) return ++failures, void();
    testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = upper(path) WHERE content_id = " + *second);
    const Track listed = *stick.oneLibraryRow(first->own);
    std::vector<CuePoint> aligned = listed.cues;
    aligned.front().positionMs += 3.0;  // a hot cue: the tables are compared by their hot cues
    const auto result = save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), listed, aligned, 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the alignment saves");
    check(sameCues(hotOnly(stick.table(first->own)), hotOnly(aligned)), "the listed row's cue table");
    check(sameCues(hotOnly(stick.table(*second)), hotOnly(aligned)),
          "the other spelling's cue table too: " + describe(stick.table(*second)) + " against " + describe(aligned));
}

// ---- the writer's own entry, writeCuesForContents() -----------------------

void writerEntry()
{
    namespace ol = infrastructure::onelibrary;
    {
        // Several rows naming one file, a duplicate id among them.
        Stick stick = freshStick("writer_shared");
        const auto first = testing::giveOneLibraryItsOwnAnalysis(stick.str(), "102", false);
        const auto second = first ? testing::addOneLibraryRowSharingItsFile(stick.str(), first->own) : std::nullopt;
        if (!second) return ++failures, void();
        const std::vector<CuePoint> cues = with(stick.file(first->own), padEight());
        {
            ol::OneLibraryCueWriter writer(stick.pioneer());
            const std::int64_t a = std::stoll(first->own);
            const std::int64_t b = std::stoll(*second);
            writer.writeCuesForContents({a, b, a}, cues);
        }
        check(sameCues(stick.file(first->own), cues), "rows sharing a file: the file");
        check(holdsPadEight(stick.table(first->own)) && holdsPadEight(stick.table(*second)), "and both tables");
    }
    auto t = twoRows("writer_mixed");
    if (!t) return ++failures, void();
    const auto refused = [&](const std::vector<std::int64_t> &ids, const std::string &what) {
        bool threw = false;
        try {
            ol::OneLibraryCueWriter writer(t->stick.pioneer());
            writer.writeCuesForContents(ids, with(t->device, padEight()));
        } catch (const std::exception &e) {
            threw = true;
            std::cout << what << ": refused: " << e.what() << "\n";
        }
        check(threw, what + ": refused");
        deviceAsItWas(*t, what);
        ownRowAsItWas(*t, what);
    };
    refused({std::stoll(t->shared), std::stoll(t->own)}, "rows naming different files");
    refused({std::stoll(t->shared), 999999}, "an unknown id among known ones");
    {
        ol::OneLibraryCueWriter writer(t->stick.pioneer());
        writer.writeCuesForContents({}, with(t->device, padEight()));
    }
    deviceAsItWas(*t, "an empty list");
    ownRowAsItWas(*t, "an empty list");
}

// ---- the command line -----------------------------------------------------

std::string run(const std::string &command, const fs::path &out)
{
    const std::string line = command + " > \"" + pathToUtf8(out) + "\" 2>&1";
    std::cout << "running: " << line << "\n";
    const int status = std::system(line.c_str());
    std::ifstream in(out);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    std::cout << text << "(exit " << status << ")\n";
    return text;
}

// rekordbox's row 102 keeps only its memory cue, in its own file (the
// OneLibrary row with files of its own keeps its hot cues), Engine's row
// of the file gets two hot cues, and every other Engine row goes: Sync
// plans one copy, Engine's hot cues onto rekordbox's row. (The fixture's
// other rekordbox rows name analysis files that are not on it, which a
// copy onto them cannot write.)
bool engineHotCuesForDeviceLibrary(TwoRows &t)
{
    std::vector<CuePoint> memory;
    for (const CuePoint &cue : t.device) {
        if (cue.kind == CuePoint::Kind::Memory) {
            memory.push_back(cue);
        }
    }
    if (memory.empty() || memory.size() == t.device.size()) {
        return false;
    }
    infrastructure::rekordbox::RekordboxCueWriter(t.stick.pioneer()).writeHotCues("102", memory);
    t.device = t.stick.device();
    t.sharedTable = t.stick.table(t.shared);

    const std::string file = deviceRow(t).filename;
    const std::string engine = pathToUtf8(t.stick.root / "Engine Library");
    std::string engineId;
    for (const Track &row : infrastructure::engine::LibdjinteropEngineReader(engine).readTracks()) {
        if (row.filename == file) {
            engineId = row.sourceId;
        }
    }
    if (engineId.empty()) {
        return false;
    }
    CuePoint padOne = padEight();
    padOne.hotCueNumber = 1;
    padOne.positionMs = 1024.0;
    infrastructure::engine::LibdjinteropEngineCueWriter(engine).writeHotCues(engineId, {padOne, padEight()});
    sqlite3 *db = nullptr;
    const std::string mdb = pathToUtf8(t.stick.root / "Engine Library" / "Database2" / "m.db");
    if (sqlite3_open(mdb.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    const bool ok = sqlite3_exec(db, ("DELETE FROM Track WHERE id != " + engineId + ";").c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok && sameCues(t.device, memory);
}

void cliSync()
{
    auto t = twoRows("cli_sync");
    if (!t) return ++failures, void();
    check(engineHotCuesForDeviceLibrary(*t), "only Engine holds hot cues for 102's file");
    const std::string cli = std::string("SEABASS_IGNORE_REMOVABLE_MEDIA=1 \"") + SEABASS_CLI + "\"";
    const std::string args = " sync --rekordbox \"" + t->stick.pioneer() + "\" --engine \""
        + pathToUtf8(t->stick.root / "Engine Library") + "\"";
    const std::string dry = run(cli + args + " --dry-run", t->stick.root.parent_path() / "cli_sync_dry.txt");
    const std::string file = deviceRow(*t).filename;
    check(dry.find("Would copy cues to rekordbox") != std::string::npos
              && dry.find(file, dry.find("Would copy cues to rekordbox")) != std::string::npos,
          "the dry run plans a copy onto rekordbox's row of " + file);
    const std::string out = run(cli + args + " --auto", t->stick.root.parent_path() / "cli_sync.txt");
    check(out.find("cannot tell") != std::string::npos, "the command line says it cannot tell which row");
    deviceAsItWas(*t, "seabass-cli sync onto DeviceLibrary's row");
    ownRowAsItWas(*t, "seabass-cli sync onto DeviceLibrary's row");
}

}  // namespace

int main(int argc, char **argv)
{
    const std::map<std::string, std::function<void()>> cases = {
        {"remove-junk-mirror", removeJunkMirror},
        {"remove-junk-own", removeJunkOwnRow},
        {"add-cue-mirror", addCueMirror},
        {"add-cue-own", addCueOwnRow},
        {"repair-own", repairOwnRow},
        {"merge-cues-mirror", mergeCuesMirror},
        {"adapter-own", adapterOwnRow},
        {"repair-device", repairDeviceLibrarySurvivor},
        {"restore-metadata-device", restoreMetadataDeviceLibrary},
        {"cleanup-survivor", cleanUpSurvivorMirror},
        {"sync-device", syncOntoDeviceLibrary},
        {"sync-own", syncOntoOwnRow},
        {"sync-twins", syncOntoTwinRows},
        {"sync-onelibrary-only", syncOntoOneLibraryOnlyFile},
        {"align-no-path", alignRowWithoutPath},
        {"align-spellings", alignTwinsInTwoSpellings},
        {"writer-entry", writerEntry},
        {"cli-sync", cliSync},
    };
    if (argc != 2 || cases.count(argv[1]) == 0) {
        std::cerr << "usage: onelibrary_row_writes_test <case>\n";
        return 2;
    }
    try {
        cases.at(argv[1])();
    } catch (const std::exception &e) {
        std::cerr << "FAIL: threw: " << e.what() << "\n";
        ++failures;
    }
    if (failures == 0) {
        std::cout << argv[1] << " OK\n";
    }
    return failures == 0 ? 0 : 1;
}
