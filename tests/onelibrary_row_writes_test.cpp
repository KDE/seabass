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

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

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
#include <sstream>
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
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "hang_limit.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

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

// The microseconds the cue table keeps for a time in milliseconds, cut as
// writeCueRows() cuts them, so a table read back compares exactly.
std::int64_t tableUsec(double ms)
{
    return static_cast<std::int64_t>(ms * 1000.0);
}

// The cue table holds exactly `expected`, every kind of it: memory cues
// and loops as well as hot cues, in any order. The table keeps a kind
// (0 memory, 1 to 8 the pad), the in and out time and the loop flag, so
// those are what is compared, and exactly: a mirror that dropped memory
// cues or loops, moved a cue or lost a loop's end must not pass. (Colour
// and comment the table keeps in its own form, so they are not compared
// here.)
bool tableHolds(const std::vector<CuePoint> &table, const std::vector<CuePoint> &expected)
{
    if (table.size() != expected.size()) {
        return false;
    }
    const auto same = [](const CuePoint &row, const CuePoint &cue) {
        return row.kind == cue.kind && (cue.kind != CuePoint::Kind::Hot || row.hotCueNumber == cue.hotCueNumber)
            && row.isLoop == cue.isLoop && std::llround(row.positionMs * 1000.0) == tableUsec(cue.positionMs)
            && (!cue.isLoop || std::llround(row.loopEndMs * 1000.0) == tableUsec(cue.loopEndMs));
    };
    std::vector<bool> used(table.size(), false);
    for (const CuePoint &cue : expected) {
        bool found = false;
        for (std::size_t i = 0; i < table.size() && !found; ++i) {
            if (!used[i] && same(table[i], cue)) {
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

CuePoint padEight()
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = 8;
    cue.positionMs = 45000.0;
    cue.color = "#FF0000";
    return cue;
}

// A memory loop: the fixture's row 102 holds no loop, so the cases that
// write one give the table's loop flag and out time something to keep.
CuePoint memoryLoop()
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = 30000.0;
    cue.isLoop = true;
    cue.loopEndMs = 32000.0;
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
    check(tableHolds(t.stick.table(t.shared), expected),
          what + ": the shared row's cue table follows it, every kind: " + describe(t.stick.table(t.shared))
              + " against " + describe(expected));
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
    check(tableHolds(t->stick.table(t->own), expected),
          "and its cue table, every kind: " + describe(t->stick.table(t->own)) + " against " + describe(expected));
    deviceAsItWas(*t, "Remove Junk Cues on the OneLibrary row with files of its own");
}

std::shared_ptr<AddCueChange> addPadEight(const TwoRows &t, const QString &format, const std::string &sourceId)
{
    const CuePoint cue = padEight();
    return std::make_shared<AddCueChange>(format, t.stick.pioneerQ(), QString::fromStdString(sourceId), cue.positionMs,
                                          QStringLiteral("hot"), cue.hotCueNumber, QString::fromStdString(cue.color),
                                          QString(), false, 0.0, QStringLiteral("102"));
}

// Row 102 is another song than the page showed (#626): in neither library
// does it get the cue.
void addCueToAnotherSong()
{
    auto t = twoRows("add_cue_another_song");
    if (!t) return ++failures, void();
    const auto deviceFile = t->stick.file(t->shared);
    const auto deviceTable = t->stick.table(t->shared);
    for (const auto &[format, id] : {std::pair<QString, std::string>{QStringLiteral("rekordbox"), "102"},
                                     std::pair<QString, std::string>{QStringLiteral("onelibrary"), t->own}}) {
        const CuePoint cue = padEight();
        const auto change = std::make_shared<AddCueChange>(
            format, t->stick.pioneerQ(), QString::fromStdString(id), cue.positionMs, QStringLiteral("hot"),
            cue.hotCueNumber, QString::fromStdString(cue.color), QString(), false, 0.0, QStringLiteral("Shown"),
            pathToQString(t->stick.root / "Contents" / "shown.mp3"));
        const auto result = save(t->stick, {change});
        check(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()},
              "a cue for another song is left alone in " + format.toStdString());
        check(result.notes.join(QStringLiteral(" ")).contains(QStringLiteral("names another file now")),
              "and the summary says why: " + result.notes.join(QStringLiteral(" ")).toStdString());
        check(sameCues(t->stick.file(t->shared), deviceFile) && sameCues(t->stick.table(t->shared), deviceTable),
              "row 102 has its cues as before");
        ownRowAsItWas(*t, "a cue for another song");
    }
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
    issue.survivorCues = with(with(t->device, padEight()), memoryLoop());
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
    proposal.cues = with(with(t->device, padEight()), memoryLoop());
    proposal.cuesOffered = true;
    const auto result = save(t->stick, {std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"),
                                                                                 t->stick.pioneerQ(), QStringLiteral("102"),
                                                                                 proposal, 1)});
    check(result.error.isEmpty(), "the restore saves");
    mirroredOnlyIntoTheSharedRow(*t, proposal.cues, "Restore Metadata onto DeviceLibrary's row");
}

// A byte for byte copy of 102's audio file in a folder of its own as a
// second DeviceLibrary row, with no OneLibrary row: a copy Clean Up
// removes. With `cues`, it has an analysis file of its own holding them;
// without, it has no cues. Read back as the reader gives it.
std::optional<Track> deviceLibraryCopyOf102(const TwoRows &t, const std::vector<CuePoint> *cues = nullptr)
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
        if (cues != nullptr) {
            // The kept row's analysis files, copied into a folder of the
            // copy's own and given its cues below.
            const fs::path from = t.stick.root / pathFromUtf8(device.analysisFile.substr(1));
            const fs::path into = t.stick.root / "PIONEER" / "USBANLZ" / "P0C0" / "00000001";
            fs::create_directories(into);
            for (const char *ext : {".DAT", ".EXT", ".2EX"}) {
                const fs::path file = fs::path(from).replace_extension(ext);
                if (fs::exists(file)) {
                    fs::copy_file(file, into / file.filename(), fs::copy_options::overwrite_existing);
                }
            }
            row.analyzePath = "/" + pathToGenericUtf8(fs::relative(into / from.filename(), t.stick.root));
        }
        id = rows.addTrack(row);
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    if (cues != nullptr) {
        const auto listed = testing::deviceLibraryRowWithCues(t.stick.str(), std::to_string(id));
        if (!listed || listed->analysisFile.empty()
            || !rb::RekordboxCueWriter(t.stick.pioneer()).writeCuesToAnalysisFile(listed->analysisFile, *cues)) {
            std::cerr << "the copy did not get an analysis file of its own\n";
            return std::nullopt;
        }
    }
    return testing::deviceLibraryRowWithCues(t.stick.str(), std::to_string(id));
}

// A copy as Clean Up's scan hands it over: folded, knowing its own row as
// export.pdb holds it. A plan the scan could not fold is left alone on a
// stick with OneLibrary (#424): nothing tells what OneLibrary held then.
Track foldedAsScanned(Track copy)
{
    domain::CatalogRowRef ref{"rekordbox", copy.sourceId, copy.cues};
    ref.analysisFile = copy.analysisFile;
    ref.cuesDamaged = copy.cuesDamaged;
    ref.cueRateUnverified = copy.cueRateUnverified;
    ref.annotation = domain::TrackAnnotation{copy.rating, copy.comment};
    copy.catalogRows = {ref};
    return copy;
}

void cleanUpSurvivorMirror()
{
    auto t = twoRows("cleanup_survivor");
    if (!t) return ++failures, void();
    // The copy that goes holds the pad the kept row lacks: a plan the scan
    // folded merges the rows' own cues into DeviceLibrary's file. The
    // copy has no OneLibrary row, so nothing leaves OneLibrary and its
    // rows are not written (the limit CleanupGroupChange::apply() states:
    // its merged set would go over a row the plan never read).
    const std::vector<CuePoint> given = with(t->device, padEight());
    const auto doomed = deviceLibraryCopyOf102(*t, &given);
    if (!doomed) return ++failures, void();
    domain::DuplicateCleanupPlan plan;
    plan.survivor = foldedAsScanned(deviceRow(*t));
    plan.toRemove = {foldedAsScanned(*doomed)};
    plan.group.tracks = {plan.survivor, plan.toRemove.front()};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = with(t->device, padEight());
    const auto result =
        save(t->stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), t->stick.pioneerQ(), plan, 1)});
    check(result.error.isEmpty(), "the clean up saves");
    const std::string what = "Clean Up's survivor, DeviceLibrary's row";
    check(sameCues(t->stick.device(), plan.mergedCuesForSurvivor),
          what + ": DeviceLibrary's file gains the copy's pad: " + describe(t->stick.device()));
    check(sameCues(t->stick.table(t->shared), t->sharedTable),
          what + ": the shared row's cue table is not written: " + describe(t->stick.table(t->shared)));
    ownRowAsItWas(*t, what);
}

// Two copies of one song that no catalog lists, on a stick with OneLibrary:
// neither has a row to fold, nor a row OneLibrary could hold anything for, so
// the save does not leave them alone as a plan the scan could not fold
// (#424).
void cleanUpStraysOnly()
{
    const Stick stick = freshStick("cleanup_strays");
    const fs::path folder = stick.root / "Contents" / "strays";
    fs::create_directories(folder);
    const auto stray = [&](const std::string &name, std::uint64_t bytes) {
        const fs::path file = folder / name;
        std::ofstream(file, std::ios::binary) << std::string(bytes, '\0');
        Track t;
        t.sourceId = pathToUtf8(file);
        t.format = "disk";
        t.isUnreferenced = true;
        t.filename = name;
        t.filePath = pathToUtf8(file);
        t.title = "Stray";
        t.durationSeconds = 200;
        t.bitrate = 320;
        t.fileSizeBytes = bytes;
        return t;
    };
    domain::DuplicateCleanupPlan plan;
    plan.survivor = stray("kept.mp3", 40000);
    plan.toRemove = {stray("other.mp3", 30000)};
    plan.group.tracks = {plan.survivor, plan.toRemove.front()};
    plan.removedShiftMs = {0.0};
    const auto result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    check(result.error.isEmpty(), "the clean up of unlisted files saves: " + result.error.toStdString());
    check(result.leftAloneIds.isEmpty() && result.skippedIds.isEmpty(),
          "the clean up of unlisted files is not left alone: " + result.notes.join(QStringLiteral(" ")).toStdString());
}

// Clean Up and Library Health's repair each remove a DeviceLibrary copy that
// OneLibrary does not list. A OneLibrary row in another spelling of that
// copy's path goes with it only while it can be no other file's (#417, #432).
void removeInAnotherSpelling(bool cleanUp, bool unlookable)
{
    const std::string by = cleanUp ? "Clean Up" : "the repair";
    const std::string name = std::string(cleanUp ? "cleanup" : "repair") + (unlookable ? "_unlookable" : "_spelled");
    auto t = twoRows(name);
    if (!t) return ++failures, void();
    const auto doomed = deviceLibraryCopyOf102(*t);
    if (!doomed) return ++failures, void();

    std::string stored = "/" + pathToGenericUtf8(fs::relative(pathFromUtf8(doomed->filePath), t->stick.root));
    const std::size_t folder = stored.find("removed copy");
    stored.replace(folder, 12, "REMOVED COPY");
    const fs::path named = pathFromUtf8(t->stick.str() + stored);
    const std::string row = testing::copyOneLibraryRow(t->stick.str(), t->own);
    std::string quoted;
    for (const char c : stored) {
        quoted += c;
        if (c == '\'') {
            quoted += c;
        }
    }
    testing::execOnOneLibrary(t->stick.str(), "UPDATE content SET path = '" + quoted + "' WHERE content_id = " + row);

    bool stays = true;
    if (unlookable) {
        fs::create_directories(named.parent_path());
        if (!testing::makeUnlookable(named)) {
            return;
        }
    } else if (fs::exists(named)) {
        stays = false;  // one file however it is spelled: the copy's own row
    } else {
        fs::create_directories(named.parent_path());
        fs::copy_file(pathFromUtf8(doomed->filePath), named);
    }

    std::shared_ptr<PendingChange> change;
    if (cleanUp) {
        domain::DuplicateCleanupPlan plan;
        plan.survivor = foldedAsScanned(deviceRow(*t));
        plan.toRemove = {foldedAsScanned(*doomed)};
        plan.group.tracks = {plan.survivor, plan.toRemove.front()};
        plan.removedShiftMs = {0.0};
        plan.mergedCuesForSurvivor = t->device;
        change = std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), t->stick.pioneerQ(), plan, 1);
    } else {
        domain::LibraryConsistencyIssue issue;
        issue.survivor = deviceRow(*t);
        issue.brokenGroup = {*doomed};
        // Only a copy whose file is gone is repaired.
        fs::remove(pathFromUtf8(doomed->filePath));
        // Where capitals make no other file, that was the unlookable one too:
        // it is the copy's own row again, and its file is gone.
        stays = stays && fs::symlink_status(named).type() != fs::file_type::not_found;
        change = std::make_shared<RepairIssueChange>(t->stick.pioneerQ(), issue, 1);
    }
    const auto result = save(t->stick, {change});
    check(result.error.isEmpty(), by + " saves: " + result.error.toStdString());
    check(!testing::deviceLibraryRowWithCues(t->stick.str(), doomed->sourceId),
          by + " removes the copy's DeviceLibrary row");
    check(t->stick.oneLibraryRow(row).has_value() == stays,
          by + (!stays           ? " takes the copy's own row in another spelling"
                    : unlookable ? " keeps a row whose file cannot be looked at"
                                 : " keeps a row that names another file"));
}

void removalsInAnotherSpelling()
{
    for (const bool cleanUp : {true, false}) {
        for (const bool unlookable : {true, false}) {
            removeInAnotherSpelling(cleanUp, unlookable);
        }
    }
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

// The row of its own in another spelling of the path than the row naming
// DeviceLibrary's files, either way round, and both in folded spellings
// with none exact: the row of its own is found all the same, and Sync
// still cannot tell.
void syncOntoDeviceLibraryRowsInOtherSpellings()
{
    struct Spelling
    {
        const char *name;
        std::string shared;
        std::string own;
    };
    for (const Spelling &spelling : {Spelling{"own_in_capitals", "", "upper(path)"},
                                     Spelling{"shared_in_capitals", "upper(path)", ""},
                                     Spelling{"two_folded", "upper(path)", "lower(path)"}}) {
        const std::string what = std::string("Sync onto DeviceLibrary's row, ") + spelling.name;
        auto t = twoRows(std::string("sync_device_") + spelling.name);
        if (!t) {
            ++failures;
            continue;
        }
        for (const auto &[id, path] : {std::pair{t->shared, spelling.shared}, std::pair{t->own, spelling.own}}) {
            if (!path.empty()) {
                testing::execOnOneLibrary(t->stick.str(), "UPDATE content SET path = " + path + " WHERE content_id = " + id);
            }
        }
        const auto result = save(t->stick, {syncOnto(*t, deviceRow(*t), with(t->device, padEight()))});
        leftAloneBySync(*t, result, what);
    }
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
    const std::vector<CuePoint> aTable = t->stick.table(a);
    const std::vector<CuePoint> bTable = t->stick.table(b);
    check(!sameCues(aFile, bFile), "the two rows of the file hold different cues");
    check(!aTable.empty() && !bTable.empty(), "and both have cue tables, which a write would change");
    const auto result = save(t->stick, {syncOnto(*t, *t->stick.oneLibraryRow(b), with(bFile, padEight()))});
    check(result.error.isEmpty() && result.leftAloneIds.size() == 1, "the sync is left alone");
    check(sameCues(t->stick.file(a), aFile) && sameCues(t->stick.file(b), bFile), "both rows' files as they were");
    // Nothing written anywhere: a write that skipped the files but still
    // reached a table would leave the row's table and file disagreeing.
    check(tableHolds(t->stick.table(a), aTable),
          "the first row's cue table as it was: " + describe(t->stick.table(a)) + " against " + describe(aTable));
    check(tableHolds(t->stick.table(b), bTable),
          "the second row's cue table as it was: " + describe(t->stick.table(b)) + " against " + describe(bTable));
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

// The twin rows above, but the rows sharing the analysis file cannot be
// looked up (the content table's path column is renamed for the save, so
// the query asking for them fails): Sync cannot tell which rows the cues
// belong to, and leaves the track alone rather than write one row's table
// and the file the other row names too.
void syncOntoRowsThatCannotBeLookedUp()
{
    Stick stick = freshStick("sync_unread");
    const auto first = testing::giveOneLibraryItsOwnAnalysis(stick.str(), "102", false);
    if (!first) return ++failures, void();
    const auto second = testing::addOneLibraryRowSharingItsFile(stick.str(), first->own);
    if (!second) return ++failures, void();
    const auto target = stick.oneLibraryRow(first->own);
    if (!target) return ++failures, void();
    const std::vector<CuePoint> device = stick.device();
    const std::vector<CuePoint> before = stick.file(first->own);
    const std::vector<CuePoint> firstTable = stick.table(first->own);
    const std::vector<CuePoint> secondTable = stick.table(*second);
    TwoRows t{stick, *second, first->own, device, before, {}, {}};
    testing::execOnOneLibrary(stick.str(), "ALTER TABLE content RENAME COLUMN path TO pathElsewhere");
    const auto result = save(stick, {syncOnto(t, *target, with(before, padEight()))});
    testing::execOnOneLibrary(stick.str(), "ALTER TABLE content RENAME COLUMN pathElsewhere TO path");
    check(result.error.isEmpty() && result.leftAloneIds.size() == 1 && result.skippedIds.size() == 1,
          "the sync is left alone: error '" + result.error.toStdString() + "', left alone "
              + std::to_string(result.leftAloneIds.size()));
    check(!result.notes.isEmpty() && result.notes.front().contains(QStringLiteral("cannot tell")),
          "and the summary says why: " + result.notes.join(QStringLiteral(" | ")).toStdString());
    check(sameCues(stick.file(first->own), before), "the shared file as it was: " + describe(stick.file(first->own)));
    check(tableHolds(stick.table(first->own), firstTable), "the first row's cue table as it was");
    check(tableHolds(stick.table(*second), secondTable), "the second row's cue table as it was");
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
    aligned.front().positionMs += 3.0;
    const auto result = save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), listed, aligned, 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the alignment saves");
    check(tableHolds(stick.table(first->own), aligned),
          "the listed row's cue table: " + describe(stick.table(first->own)) + " against " + describe(aligned));
    check(tableHolds(stick.table(*second), aligned),
          "the other spelling's cue table too: " + describe(stick.table(*second)) + " against " + describe(aligned));
}

// A row sharing the listed row's analysis file whose cue table is out of
// step with that file before the save (a cue 4 s later, one gone): the
// file is what the players read and what the change checked, the table a
// copy of it no player reads, so the save brings that table in line with
// the listed row's cues, and the summary claims the listed row's cue
// moved and nothing else.
void alignSiblingWithATableOutOfStep()
{
    Stick stick = freshStick("align_sibling_table");
    const auto first = testing::giveOneLibraryItsOwnAnalysis(stick.str(), "102", false);
    if (!first) return ++failures, void();
    const auto second = testing::addOneLibraryRowSharingItsFile(stick.str(), first->own);
    if (!second) return ++failures, void();
    const std::string firstCue = "(SELECT min(cue_id) FROM cue WHERE content_id = " + *second + ")";
    const std::string lastCue = "(SELECT max(cue_id) FROM cue WHERE content_id = " + *second + ")";
    testing::execOnOneLibrary(stick.str(), "UPDATE cue SET inUsec = inUsec + 4000000, outUsec = outUsec + 4000000 "
                                           "WHERE cue_id = " + firstCue);
    testing::execOnOneLibrary(stick.str(), "DELETE FROM hotCueBankList_cue WHERE cue_id = " + lastCue);
    testing::execOnOneLibrary(stick.str(), "DELETE FROM cue WHERE cue_id = " + lastCue);
    const Track listed = *stick.oneLibraryRow(first->own);
    const std::vector<CuePoint> device = stick.device();
    if (tableHolds(stick.table(*second), listed.cues) || !tableHolds(stick.table(first->own), listed.cues)
        || !sameCues(stick.file(*second), listed.cues)) {
        std::cerr << "the second row's table is not out of step with the file the two rows share\n";
        return ++failures, void();
    }
    std::vector<CuePoint> aligned = listed.cues;
    aligned.front().positionMs += 3.0;
    const auto change = std::make_shared<AlignCuesChange>(stick.pioneerQ(), listed, aligned, 0.0, 1);
    std::ostringstream said;
    std::streambuf *const cerrWas = std::cerr.rdbuf(said.rdbuf());
    const auto result = save(stick, {change});
    std::cerr.rdbuf(cerrWas);
    std::cerr << said.str();
    // The sibling's table was the listed row's less one cue: said, by id
    // and count.
    const std::string note = "note: onelibrary: content_id " + *second + "'s cue table held "
        + std::to_string(listed.cues.size() - 1) + " cue row(s) differing from content_id " + first->own + "'s "
        + std::to_string(listed.cues.size());
    check(said.str().find(note) != std::string::npos, "the table brought in line is said: " + said.str());
    check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty(), "the alignment saves");
    check(result.notes.isEmpty(), "and the summary has nothing to add: " + result.notes.join(QStringLiteral(" | ")).toStdString());
    check(change->unitsWritten() == 1, "the one cue moved is what it counts: " + std::to_string(change->unitsWritten()));
    check(sameCues(stick.file(first->own), aligned), "the shared file: " + describe(stick.file(first->own)));
    check(tableHolds(stick.table(first->own), aligned), "the listed row's cue table: " + describe(stick.table(first->own)));
    check(tableHolds(stick.table(*second), aligned),
          "the other row's cue table is brought in line: " + describe(stick.table(*second)) + " against " + describe(aligned));
    check(sameCues(stick.device(), device), "DeviceLibrary's file is not touched");
}

// ---- rows naming DeviceLibrary's file under another path ------------------

// OneLibrary's row of 102 (naming DeviceLibrary's analysis file) and a
// second row naming that file too, their stored paths as `spell` leaves
// them: Align Cue Points hides both by the file they name, so a
// DeviceLibrary change has to reach both by it, whatever the path says.
struct RowsOfDeviceLibrarysFile
{
    Stick stick;
    std::string first;
    std::string second;
};

std::optional<RowsOfDeviceLibrarysFile> rowsOfDeviceLibrarysFile(const std::string &name,
                                                                 const std::string &firstPath,
                                                                 const std::string &secondPath)
{
    RowsOfDeviceLibrarysFile r{freshStick(name), {}, {}};
    const Track device = *testing::deviceLibraryRowWithCues(r.stick.str(), "102");
    infrastructure::onelibrary::OneLibraryReader reader(r.stick.pioneer(), infrastructure::ReadFor::Writing);
    for (const Track &row : reader.readTracks()) {
        if (application::normalizedPathKey(row.filePath) == application::normalizedPathKey(device.filePath)
            && application::normalizedPathKey(row.analysisFile) == application::normalizedPathKey(device.analysisFile)) {
            r.first = row.sourceId;
        }
    }
    if (r.first.empty()) {
        std::cerr << "OneLibrary has no row of 102 naming DeviceLibrary's file\n";
        return std::nullopt;
    }
    const auto second = testing::addOneLibraryRowSharingItsFile(r.stick.str(), r.first);
    if (!second) {
        return std::nullopt;
    }
    r.second = *second;
    // The stored path, "/Contents/..." as the column keeps it, rewritten
    // in SQL so the spelling is exactly the one asked for.
    for (const auto &[id, path] : {std::pair{r.first, firstPath}, std::pair{r.second, secondPath}}) {
        if (!path.empty()) {
            testing::execOnOneLibrary(r.stick.str(), "UPDATE content SET path = " + path + " WHERE content_id = " + id);
        }
    }
    const auto a = r.stick.oneLibraryRow(r.first);
    const auto b = r.stick.oneLibraryRow(r.second);
    if (!a || !b || a->analysisFile != device.analysisFile || b->analysisFile != device.analysisFile
        || !sameCues(a->cues, device.cues) || !tableHolds(r.stick.table(r.second), device.cues)) {
        std::cerr << "the two rows do not both name DeviceLibrary's file with its cues\n";
        return std::nullopt;
    }
    return r;
}

// Every spelling: the DeviceLibrary row aligned, and both rows' cue
// tables hold what its file now holds.
void alignDeviceLibraryRowsInOtherSpellings()
{
    struct Spelling
    {
        const char *name;
        std::string first;
        std::string second;
    };
    const std::vector<Spelling> spellings{
        // The first row exact, the second in capitals: an exact spelling
        // hid the folded one from a lookup by path.
        {"beside_exact", "", "upper(path)"},
        // Neither exact, both folded: a lookup by path answered "no row"
        // and nothing was mirrored at all.
        {"two_folded", "upper(path)", "lower(path)"},
        // A path no fold makes the same, the analysis file DeviceLibrary's.
        {"unmerged", "", "'/Contents/Elsewhere/' || fileName"},
    };
    for (const Spelling &spelling : spellings) {
        const std::string what = std::string("align, ") + spelling.name;
        auto r = rowsOfDeviceLibrarysFile(std::string("align_device_") + spelling.name, spelling.first, spelling.second);
        if (!r) {
            ++failures;
            continue;
        }
        const Track device = *testing::deviceLibraryRowWithCues(r->stick.str(), "102");
        std::vector<CuePoint> aligned = device.cues;
        aligned.front().positionMs += 3.0;
        const auto result =
            save(r->stick, {std::make_shared<AlignCuesChange>(r->stick.pioneerQ(), device, aligned, 0.0, 1)});
        check(result.error.isEmpty() && result.skippedIds.isEmpty(), what + ": the alignment saves");
        check(sameCues(r->stick.device(), aligned), what + ": DeviceLibrary's file: " + describe(r->stick.device()));
        check(tableHolds(r->stick.table(r->first), aligned),
              what + ": the first row's cue table: " + describe(r->stick.table(r->first)) + " against " + describe(aligned));
        check(tableHolds(r->stick.table(r->second), aligned),
              what + ": the second row's cue table: " + describe(r->stick.table(r->second)) + " against "
                  + describe(aligned));
    }
}

// The same through the helper every other DeviceLibrary cue change
// mirrors with (mirrorCuesToSharingRowsOrExplain()), Restore Cues here,
// with no row in the exact spelling.
void mergeCuesIntoRowsInOtherSpellings()
{
    auto r = rowsOfDeviceLibrarysFile("merge_cues_spellings", "upper(path)", "lower(path)");
    if (!r) return ++failures, void();
    domain::RestoreCandidate candidate;
    candidate.stickTrack = *testing::deviceLibraryRowWithCues(r->stick.str(), "102");
    candidate.localTrack = candidate.stickTrack;
    candidate.mergedCues = with(candidate.stickTrack.cues, padEight());
    const auto result =
        save(r->stick, {std::make_shared<MergeCuesChange>(QStringLiteral("rekordbox"), r->stick.pioneerQ(), candidate)});
    check(result.error.isEmpty(), "the restore saves");
    check(sameCues(r->stick.device(), candidate.mergedCues), "DeviceLibrary's file: " + describe(r->stick.device()));
    check(tableHolds(r->stick.table(r->first), candidate.mergedCues),
          "the first row's cue table: " + describe(r->stick.table(r->first)));
    check(tableHolds(r->stick.table(r->second), candidate.mergedCues),
          "the second row's cue table: " + describe(r->stick.table(r->second)));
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

// ---- the writer's lookups, keyed only where the key can agree -------------

// contentIdsWithAnalysisOf() and contentIdsSharingFiles() key only the
// rows a LIKE on a part of the path can find. Their answers are checked
// here against the rows the key itself picks out of the whole table,
// over spellings the key folds (case, '\', a trailing space, "." parts,
// combining marks), a name holding LIKE's own wildcards, and rows whose
// path holds the name without being the file.
void writerLookups()
{
    namespace ol = infrastructure::onelibrary;
    using application::normalizedPathKey;
    struct Family
    {
        const char *name;
        std::string rename;  // SQL for the first row's path, empty to keep it
        std::vector<std::string> spellings;
    };
    const std::vector<Family> families{
        {"ascii", "", {"upper(path)", "replace(path, '/', '\\')", "path || ' '", "replace(path, '/Contents/', '/Contents/./')",
                       "path || '.bak'", "replace(path, 'beats-', 'beatsX-')"}},
        {"wildcards", "replace(path, 'beats-', 'be_ts%-')", {"upper(path)", "replace(path, 'be_ts%-', 'beXts%-')",
                                                             "replace(path, 'be_ts%-', 'be_tsX-')"}},
        {"marks", "replace(path, 'beats-', 'Ärger-')",
         {"replace(path, 'Ärger-', 'ärger-')", "replace(path, 'Ärger-', 'A' || char(776) || 'rger-')",
          "replace(path, 'Ärger-', 'Arger-')"}},
    };
    for (const Family &family : families) {
        const std::string what = std::string("lookups, ") + family.name;
        Stick stick = freshStick(std::string("writer_lookups_") + family.name);
        const Track device = *testing::deviceLibraryRowWithCues(stick.str(), "102");
        std::string first;
        for (const Track &row : ol::OneLibraryReader(stick.pioneer(), infrastructure::ReadFor::Writing).readTracks()) {
            if (normalizedPathKey(row.filePath) == normalizedPathKey(device.filePath)) {
                first = row.sourceId;
            }
        }
        if (first.empty()) {
            ++failures;
            continue;
        }
        if (!family.rename.empty()) {
            testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = " + family.rename + " WHERE content_id = " + first);
        }
        for (const std::string &spelling : family.spellings) {
            const std::string copy = testing::copyOneLibraryRow(stick.str(), first);
            testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = " + spelling + " WHERE content_id = " + copy);
        }
        // A row of the file naming its analysis file in another spelling,
        // and one naming another file.
        const std::string otherSpelling = testing::copyOneLibraryRow(stick.str(), first);
        testing::execOnOneLibrary(stick.str(), "UPDATE content SET analysisDataFilePath = replace(analysisDataFilePath, "
                                               "'/USBANLZ/', '/USBANLZ/./') WHERE content_id = " + otherSpelling);
        const std::string otherFile = testing::copyOneLibraryRow(stick.str(), first);
        testing::execOnOneLibrary(stick.str(), "UPDATE content SET analysisDataFilePath = "
                                               "'/PIONEER/USBANLZ/P0OW/00000001/ANLZ0000.DAT' WHERE content_id = " + otherFile);

        // What the key says, over every row of the table.
        std::vector<std::int64_t> sameFile;
        std::vector<std::int64_t> namingOther;
        std::vector<std::int64_t> namingDevices;
        {
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(stick.pioneer());
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
            conn.exec(ol::oneLibraryKeyPragma(db));
            std::string pathKey;
            std::string analysisKey;
            {
                ol::SqlCipherStatement own(conn, "SELECT path, analysisDataFilePath FROM content WHERE content_id = " + first);
                own.step();
                pathKey = normalizedPathKey(own.columnText(0));
                analysisKey = normalizedPathKey(own.columnText(1));
            }
            ol::SqlCipherStatement all(conn, "SELECT content_id, path, analysisDataFilePath FROM content ORDER BY content_id");
            while (all.step()) {
                const std::int64_t id = all.columnInt64(0);
                const std::string analysis = all.columnIsNull(2) ? std::string() : normalizedPathKey(all.columnText(2));
                if (analysis == normalizedPathKey(device.analysisFile)) {
                    namingDevices.push_back(id);
                }
                if (std::to_string(id) == first || all.columnIsNull(1) || normalizedPathKey(all.columnText(1)) != pathKey) {
                    continue;
                }
                (analysis == analysisKey ? sameFile : namingOther).push_back(id);
            }
            sameFile.insert(sameFile.begin(), std::stoll(first));
        }
        // Every case has rows the key folds together and rows it keeps
        // apart, or it shows nothing.
        check(sameFile.size() >= family.spellings.size() - 1, what + ": the family has rows of one file: "
                                                                  + std::to_string(sameFile.size()));
        ol::OneLibraryCueWriter writer(stick.pioneer());
        std::vector<std::int64_t> other;
        const std::vector<std::int64_t> rows = writer.contentIdsWithAnalysisOf(std::stoll(first), &other);
        check(rows == sameFile, what + ": the rows naming its analysis file are the key's: " + std::to_string(rows.size())
                                    + " against " + std::to_string(sameFile.size()));
        check(other == namingOther, what + ": and the rows naming another: " + std::to_string(other.size()) + " against "
                                        + std::to_string(namingOther.size()));
        const std::vector<std::string> written =
            infrastructure::rekordbox::rekordboxCueFilesFor(stick.pioneer(), device.analysisFile);
        std::vector<std::int64_t> sharing = writer.contentIdsSharingFiles(device.filePath, written);
        std::sort(sharing.begin(), sharing.end());
        check(sharing == namingDevices, what + ": the rows sharing DeviceLibrary's files are those naming them: "
                                            + std::to_string(sharing.size()) + " against "
                                            + std::to_string(namingDevices.size()));
    }
}

// hasTrackAtPath() for a spelling of a file no row stores exactly, its
// one row in another: found through the keyed rows LIKE picks, a name
// holding LIKE's wildcards and one that is not ASCII among them.
void writerFindsAFileInAnotherSpelling()
{
    namespace ol = infrastructure::onelibrary;
    struct Name
    {
        const char *name;
        std::string stored;  // SQL for the row's path
        std::string asked;   // the same replacement on the path asked for
    };
    for (const Name &n : {Name{"capitals", "path", "CONTENTS"}, Name{"wildcards", "replace(path, 'beats-', 'be_ts%-')", "BE_TS%-"},
                          Name{"marks", "replace(path, 'beats-', '\xc3\x84rger-')", "a\xcc\x88rger-"}}) {
        const std::string what = std::string("a file in another spelling, ") + n.name;
        Stick stick = freshStick(std::string("writer_spelling_") + n.name);
        const Track device = *testing::deviceLibraryRowWithCues(stick.str(), "102");
        std::string first;
        for (const Track &row : ol::OneLibraryReader(stick.pioneer(), infrastructure::ReadFor::Writing).readTracks()) {
            if (application::normalizedPathKey(row.filePath) == application::normalizedPathKey(device.filePath)) {
                first = row.sourceId;
            }
        }
        if (first.empty()) {
            ++failures;
            continue;
        }
        testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = " + n.stored + " WHERE content_id = " + first);
        std::string asked = device.filePath;
        if (std::string(n.name) == "capitals") {
            asked.replace(asked.find("Contents"), 8, n.asked);
        } else {
            asked.replace(asked.find("beats-"), 6, n.asked);
        }
        ol::OneLibraryCueWriter writer(stick.pioneer());
        check(writer.hasTrackAtPath(asked), what + ": " + asked + " is listed");
        check(writer.contentIdsForFile(asked) == std::vector<std::int64_t>{std::stoll(first)}, what + ": as its one row");
    }
}

// contentIdsSharingFiles() with `written` as it may be: a row is found
// when the .DAT it names is among the files written though it has no
// .EXT on the stick, and when the files are in an analysis folder that is
// not ASCII or not below the analysis root at all, which no LIKE can pick
// for and every row is keyed for.
void writerSharingFiles()
{
    namespace ol = infrastructure::onelibrary;
    namespace rb = infrastructure::rekordbox;
    struct Place
    {
        const char *name;
        std::string dat;     // the analysis file the row is pointed at, as stored
        bool withExt;        // whether its .EXT is on the stick too
    };
    for (const Place &place : {Place{"dat_only", "/PIONEER/USBANLZ/P0DT/00000102/ANLZ0000.DAT", false},
                               Place{"not_ascii", "/PIONEER/USBANLZ/P0OW/0000\xc3\x96" "102/ANLZ0000.DAT", true},
                               Place{"not_below", "/PIONEER/ANLZ0000.DAT", true}}) {
        const std::string what = std::string("sharing files, ") + place.name;
        Stick stick = freshStick(std::string("writer_sharing_") + place.name);
        const Track device = *testing::deviceLibraryRowWithCues(stick.str(), "102");
        std::string first;
        for (const Track &row : ol::OneLibraryReader(stick.pioneer(), infrastructure::ReadFor::Writing).readTracks()) {
            if (application::normalizedPathKey(row.filePath) == application::normalizedPathKey(device.filePath)) {
                first = row.sourceId;
            }
        }
        if (first.empty()) {
            ++failures;
            continue;
        }
        const fs::path from = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), device.analysisFile));
        const fs::path to = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), place.dat));
        fs::create_directories(to.parent_path());
        fs::copy_file(from, to, fs::copy_options::overwrite_existing);
        if (place.withExt) {
            fs::copy_file(pathFromUtf8(rb::extAnlzPath(stick.pioneer(), device.analysisFile)),
                          pathFromUtf8(rb::extAnlzPath(stick.pioneer(), place.dat)), fs::copy_options::overwrite_existing);
        }
        const std::string row = testing::copyOneLibraryRow(stick.str(), first);
        testing::execOnOneLibrary(stick.str(), "UPDATE content SET analysisDataFilePath = '" + place.dat
                                                   + "' WHERE content_id = " + row);
        std::vector<std::string> written;
        for (const std::string &file : rb::rekordboxCueFilesFor(stick.pioneer(), place.dat)) {
            if (fs::exists(pathFromUtf8(file))) {
                written.push_back(file);
            }
        }
        ol::OneLibraryCueWriter writer(stick.pioneer());
        const std::vector<std::int64_t> sharing = writer.contentIdsSharingFiles(device.filePath, written);
        check(sharing == std::vector<std::int64_t>{std::stoll(row)},
              what + ": the row naming the files written, and it alone: " + std::to_string(sharing.size()) + " row(s)");
    }
}

// ---- the command line -----------------------------------------------------

int lastExit = -1;

// This test's own path, for the probe below.
std::string selfPath;
constexpr const char *PrintRemovableMediaSetting = "--print-removable-media-setting";

// The environment the CLI runs in: this one, with removable media ignored,
// so a run never finds the developer's own sticks. Set on the process, not
// as a shell prefix: std::system() is cmd.exe on Windows, which took
// "SEABASS_IGNORE_REMOVABLE_MEDIA=1" for a command and never ran the CLI.
QProcessEnvironment cliEnvironment()
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("SEABASS_IGNORE_REMOVABLE_MEDIA"), QStringLiteral("1"));
    return environment;
}

// Whether a process started that way really has the setting: this test,
// started again with the same environment, says what it was given, before
// the CLI is run at all.
bool settingReachesAStartedProcess()
{
    static int verdict = -1;
    if (verdict < 0) {
        QProcess probe;
        probe.setProcessEnvironment(cliEnvironment());
        probe.start(QString::fromStdString(selfPath), {QString::fromLatin1(PrintRemovableMediaSetting)});
        const bool finished = probe.waitForFinished(seabass::tests::HangLimitMs);
        const QString said = QString::fromUtf8(probe.readAllStandardOutput()).trimmed();
        verdict = finished && said == QStringLiteral("1") ? 1 : 0;
        if (verdict == 0) {
            std::cerr << "a started process was given SEABASS_IGNORE_REMOVABLE_MEDIA=[" << said.toStdString() << "]"
                      << std::endl;
        }
    }
    return verdict == 1;
}

// seabass-cli with these arguments, as a list: no shell, no quoting rules.
std::string runCli(const QStringList &arguments, const fs::path &out)
{
    if (!settingReachesAStartedProcess()) {
        // Never run the CLI where it could find a real stick.
        check(false, "SEABASS_IGNORE_REMOVABLE_MEDIA reaches the CLI");
        lastExit = -1;
        return {};
    }
    std::cout << "running: seabass-cli " << arguments.join(QLatin1Char(' ')).toStdString() << "\n";
    QProcess cli;
    cli.setProcessEnvironment(cliEnvironment());
    cli.setProcessChannelMode(QProcess::MergedChannels);
    cli.start(QString::fromUtf8(SEABASS_CLI), arguments);
    const bool finished = cli.waitForFinished(seabass::tests::HangLimitMs);
    lastExit = finished && cli.exitStatus() == QProcess::NormalExit ? cli.exitCode() : -1;
    const std::string text = cli.readAll().toStdString();
    // Kept beside the stick as before, for a look after a failure.
    std::ofstream(out, std::ios::binary) << text;
    std::cout << text << "(exit " << lastExit << ")\n";
    return text;
}

// rekordbox's row 102 keeps only its memory cue, in its own file (the
// OneLibrary row with files of its own keeps its hot cues), Engine's row
// of the file gets two hot cues, and every other Engine row goes: Sync
// plans one copy, Engine's hot cues onto rekordbox's row. (The fixture's
// other rekordbox rows name analysis files that are not on it, which a
// copy onto them cannot write.) One more Engine row stays, which Sync
// copies rekordbox's cues onto.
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
    // And one more Engine row Sync copies rekordbox's cues onto, so the
    // save has something to write and a summary to count it in.
    std::string alsoSynced;
    for (const Track &row : infrastructure::engine::LibdjinteropEngineReader(engine).readTracks()) {
        if (row.filename == file) {
            engineId = row.sourceId;
        } else if (row.filename == "beats-C-badcrc-44100.mp3") {
            alsoSynced = row.sourceId;
        }
    }
    if (engineId.empty() || alsoSynced.empty()) {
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
    const bool ok = sqlite3_exec(db, ("DELETE FROM Track WHERE id NOT IN (" + engineId + ", " + alsoSynced + ");").c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok && sameCues(t.device, memory);
}

void cliSync()
{
    auto t = twoRows("cli_sync");
    if (!t) return ++failures, void();
    check(engineHotCuesForDeviceLibrary(*t), "only Engine holds hot cues for 102's file");
    const QStringList args = {QStringLiteral("sync"), QStringLiteral("--rekordbox"),
                              QString::fromStdString(t->stick.pioneer()), QStringLiteral("--engine"),
                              QString::fromStdString(pathToUtf8(t->stick.root / "Engine Library"))};
    const std::string dry = runCli(args + QStringList{QStringLiteral("--dry-run")},
                                   t->stick.root.parent_path() / "cli_sync_dry.txt");
    check(dry.find(deviceRow(*t).filename) != std::string::npos, "the dry run names 102's file");
    check(dry.find("Left alone, 1 track(s): sync cannot tell which OneLibrary row their cue points belong to.")
              != std::string::npos,
          "the dry run says the track will be left alone");
    check(dry.find("Would copy cues to rekordbox") == std::string::npos, "and does not offer to copy onto it");
    const std::string out = runCli(args + QStringList{QStringLiteral("--auto")},
                                   t->stick.root.parent_path() / "cli_sync.txt");
    check(lastExit == 0, "the sync exits 0");
    check(out.find("left 1 track(s) alone: sync cannot tell which OneLibrary row their cue points belong to")
              != std::string::npos,
          "the summary counts the track left alone");
    check(out.find("synced 1 track(s) to Engine") != std::string::npos, "the other track is synced and counted");
    check(out.find("track(s) to rekordbox") == std::string::npos, "and the track left alone is not counted as synced");
    deviceAsItWas(*t, "seabass-cli sync onto DeviceLibrary's row");
    ownRowAsItWas(*t, "seabass-cli sync onto DeviceLibrary's row");
}

// Two byte for byte copies of 102's audio file as two more DeviceLibrary
// rows of one artist and title: the first with 102's cues in analysis
// files of its own, the second with none, and two OneLibrary rows for the
// second: one naming that row's analysis file, one a copy of them of its
// own holding a hot cue only it has. scan's duplicate consolidation then
// copies the first's cues onto the second.
struct DuplicateCopy
{
    std::string deviceRow;  // the second copy's DeviceLibrary row, the one written onto
    std::string sharedRow;
    std::string ownRow;
    std::vector<CuePoint> ownFile;
    std::vector<CuePoint> ownTable;
};

std::optional<DuplicateCopy> duplicatesOf102(const TwoRows &t)
{
    namespace rb = infrastructure::rekordbox;
    const Track device = deviceRow(t);
    const fs::path root = t.stick.root;
    const fs::path audio = pathFromUtf8(device.filePath);
    const auto copyAudio = [&](const std::string &folder) {
        // The same name in two folders, as copies of one song are.
        const fs::path copy = audio.parent_path() / folder / audio.filename();
        fs::create_directories(copy.parent_path());
        fs::copy_file(audio, copy, fs::copy_options::overwrite_existing);
        return "/" + pathToGenericUtf8(fs::relative(copy, root));
    };
    const auto copyAnalysis = [&](const std::string &dat) {
        const fs::path from = (root / pathFromUtf8(device.analysisFile.substr(1))).parent_path();
        const fs::path to = (root / pathFromUtf8(dat.substr(1))).parent_path();
        fs::create_directories(to);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            const fs::path file = from / (std::string("ANLZ0000.") + extension);
            if (fs::exists(file)) {
                fs::copy_file(file, to / file.filename(), fs::copy_options::overwrite_existing);
            }
        }
    };
    const std::string sourceDat = "/PIONEER/USBANLZ/P0DP/0000D0P0/ANLZ0000.DAT";
    const std::string targetDat = "/PIONEER/USBANLZ/P0DP/0000D0P1/ANLZ0000.DAT";
    const std::string ownDat = "/PIONEER/USBANLZ/P0DP/0000D0P2/ANLZ0000.DAT";
    for (const std::string &dat : {sourceDat, targetDat, ownDat}) {
        copyAnalysis(dat);
    }
    rb::RekordboxCueWriter cues(t.stick.pioneer());
    CuePoint padThree = padEight();
    padThree.hotCueNumber = 3;
    padThree.positionMs = 7000.0;
    if (!cues.writeCuesToAnalysisFile(targetDat, {}) || !cues.writeCuesToAnalysisFile(ownDat, {padThree})) {
        return std::nullopt;
    }
    const std::string sourcePath = copyAudio("copy one");
    const std::string targetPath = copyAudio("copy two");
    std::uint32_t targetId = 0;
    {
        rb::PdbRowWriter rows(pathToUtf8(root / "PIONEER" / "rekordbox" / "export.pdb"));
        for (const auto &[path, dat] : {std::pair{sourcePath, sourceDat}, std::pair{targetPath, targetDat}}) {
            rb::PdbRowWriter::NewTrack row;
            row.pathOnStick = path;
            row.title = "A Copied Song";
            row.artist = "An Artist";
            row.analyzePath = dat;
            row.durationSeconds = static_cast<int>(std::lround(device.durationSeconds));
            row.sampleRateHz = 44100;
            row.date = "2026-11-28";
            const std::uint32_t id = rows.addTrack(row);
            if (dat == targetDat) {
                targetId = id;
            }
        }
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    DuplicateCopy d;
    d.deviceRow = std::to_string(targetId);
    d.sharedRow = testing::copyOneLibraryRow(t.stick.str(), t.shared);
    d.ownRow = testing::copyOneLibraryRow(t.stick.str(), t.shared);
    for (const auto &[row, dat] : {std::pair{d.sharedRow, targetDat}, std::pair{d.ownRow, ownDat}}) {
        testing::execOnOneLibrary(t.stick.str(), "UPDATE content SET path = '" + targetPath
                                                     + "', analysisDataFilePath = '" + dat + "' WHERE content_id = " + row);
        testing::execOnOneLibrary(t.stick.str(), "DELETE FROM cue WHERE content_id = " + row);
    }
    // The row of its own has its pad 3 in its table too.
    {
        infrastructure::onelibrary::OneLibraryCueWriter writer(t.stick.pioneer());
        writer.writeCuesForContents({std::stoll(d.ownRow)}, {padThree});
    }
    d.ownFile = t.stick.file(d.ownRow);
    d.ownTable = t.stick.table(d.ownRow);
    if (!sameCues(d.ownFile, {padThree}) || !sameCues(d.ownTable, {padThree}) || !t.stick.file(d.sharedRow).empty()
        || targetId == 0 || !t.stick.device(d.deviceRow).empty()) {
        std::cerr << "the copy's OneLibrary rows are not as built: own " << describe(d.ownFile) << "\n";
        return std::nullopt;
    }
    return d;
}

// `folded`: the copy's two OneLibrary rows stored in two folded
// spellings of its path, neither exact, which the lookup of the rows of
// its own refused before it went by the key, skipping the mirror.
void cliScanConsolidation(bool folded)
{
    auto t = twoRows(folded ? "cli_scan_folded" : "cli_scan");
    if (!t) return ++failures, void();
    const auto d = duplicatesOf102(*t);
    if (!d) return ++failures, void();
    if (folded) {
        testing::execOnOneLibrary(t->stick.str(), "UPDATE content SET path = upper(path) WHERE content_id = " + d->sharedRow);
        testing::execOnOneLibrary(t->stick.str(), "UPDATE content SET path = lower(path) WHERE content_id = " + d->ownRow);
    }
    const std::string out = runCli({QStringLiteral("scan"), QStringLiteral("--auto"), QStringLiteral("--rekordbox"),
                                    QString::fromStdString(t->stick.pioneer())},
                                   t->stick.root.parent_path() / "cli_scan.txt");
    check(out.find("also wrote them to the OneLibrary copy") != std::string::npos, "the copy's shared row is mirrored");
    check(out.find("could not mirror into OneLibrary") == std::string::npos, "and the mirror does not fail");
    // The console line is what scan says; the copy's DeviceLibrary file is
    // what the players read, so it has to hold the cues copied. The shared
    // row names the same file, so the mirror writes it too: this catches a
    // consolidation that reached the file by neither write, not which of
    // the two did.
    check(sameCues(t->stick.device(d->deviceRow), t->device),
          "the copy's DeviceLibrary file has the cues copied: " + describe(t->stick.device(d->deviceRow)) + " against "
              + describe(t->device));
    check(out.find("not written to 1 OneLibrary row(s) of the file with analysis files of their own") != std::string::npos,
          "and the row of its own is said to be left as it was");
    check(tableHolds(t->stick.table(d->sharedRow), t->device),
          "the copy's shared row's table has the cues copied, every kind: " + describe(t->stick.table(d->sharedRow))
              + " against " + describe(t->device));
    check(sameCues(t->stick.file(d->ownRow), d->ownFile), "the copy's own row keeps its file: " + describe(t->stick.file(d->ownRow)));
    check(sameCues(t->stick.table(d->ownRow), d->ownTable), "and its table: " + describe(t->stick.table(d->ownRow)));
    deviceAsItWas(*t, "scan's consolidation onto the copy");
    ownRowAsItWas(*t, "scan's consolidation onto the copy");
}

// The copy's .DAT is empty, as a pulled stick can leave it: the group is
// left alone, nothing of it written, and scan goes on.
void cliScanDamagedCopy()
{
    auto t = twoRows("cli_scan_damaged");
    if (!t) return ++failures, void();
    const auto d = duplicatesOf102(*t);
    if (!d) return ++failures, void();
    const auto copy = testing::deviceLibraryRowWithCues(t->stick.str(), d->deviceRow);
    if (!copy || copy->analysisFile.empty()) {
        return check(false, "the copy's row and its analysis file");
    }
    const fs::path dat = t->stick.root / pathFromUtf8(copy->analysisFile.substr(1));
    const fs::path ext = fs::path(dat).replace_extension(".EXT");
    // Replaced, not emptied: it may be a hard link.
    check(fs::remove(dat), "the copy's .DAT was there");
    std::ofstream(dat, std::ios::binary).close();
    const auto bytesIn = [](const fs::path &file) {
        std::ifstream in(file, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    };
    const std::string extBefore = bytesIn(ext);
    const std::vector<CuePoint> tableBefore = t->stick.table(d->sharedRow);
    const std::string out = runCli({QStringLiteral("scan"), QStringLiteral("--auto"), QStringLiteral("--rekordbox"),
                                    QString::fromStdString(t->stick.pioneer())},
                                   t->stick.root.parent_path() / "cli_scan_damaged.txt");
    check(lastExit == 0, "the scan exits 0");
    check(out.find("missing on 1 other") != std::string::npos, "the copy was to get the cues");
    check(out.find("id=" + d->deviceRow + " has a damaged or empty analysis file for cue points") != std::string::npos,
          "the copy is named, with the reason");
    check(out.find("copied ") == std::string::npos && out.find("backed up to") == std::string::npos,
          "nothing is said to be copied, and nothing was backed up for it");
    check(!extBefore.empty() && bytesIn(ext) == extBefore, "the copy's .EXT is what it was");
    check(fs::file_size(dat) == 0, "and its .DAT");
    check(sameCues(t->stick.table(d->sharedRow), tableBefore), "and its cues in OneLibrary's table");
    deviceAsItWas(*t, "scan leaving the copy alone");
    ownRowAsItWas(*t, "scan leaving the copy alone");
}

}  // namespace

int main(int argc, char **argv)
{
    // The probe of settingReachesAStartedProcess().
    if (argc == 2 && std::string(argv[1]) == PrintRemovableMediaSetting) {
        const char *value = std::getenv("SEABASS_IGNORE_REMOVABLE_MEDIA");
        std::cout << (value ? value : "") << std::endl;
        return 0;
    }
    selfPath = argv[0];
    // For QProcess (the CLI cases).
    QCoreApplication app(argc, argv);
    const std::map<std::string, std::function<void()>> cases = {
        {"remove-junk-mirror", removeJunkMirror},
        {"remove-junk-own", removeJunkOwnRow},
        {"add-cue-mirror", addCueMirror},
        {"add-cue-own", addCueOwnRow},
        {"add-cue-another-song", addCueToAnotherSong},
        {"repair-own", repairOwnRow},
        {"merge-cues-mirror", mergeCuesMirror},
        {"adapter-own", adapterOwnRow},
        {"repair-device", repairDeviceLibrarySurvivor},
        {"restore-metadata-device", restoreMetadataDeviceLibrary},
        {"cleanup-survivor", cleanUpSurvivorMirror},
        {"cleanup-strays", cleanUpStraysOnly},
        {"removal-spellings", removalsInAnotherSpelling},
        {"sync-device", syncOntoDeviceLibrary},
        {"sync-own", syncOntoOwnRow},
        {"sync-device-spellings", syncOntoDeviceLibraryRowsInOtherSpellings},
        {"sync-twins", syncOntoTwinRows},
        {"sync-onelibrary-only", syncOntoOneLibraryOnlyFile},
        {"sync-rows-unknown", syncOntoRowsThatCannotBeLookedUp},
        {"align-no-path", alignRowWithoutPath},
        {"align-spellings", alignTwinsInTwoSpellings},
        {"align-device-spellings", alignDeviceLibraryRowsInOtherSpellings},
        {"align-sibling-table", alignSiblingWithATableOutOfStep},
        {"merge-cues-spellings", mergeCuesIntoRowsInOtherSpellings},
        {"writer-entry", writerEntry},
        {"writer-lookups", writerLookups},
        {"writer-sharing-files", writerSharingFiles},
        {"writer-other-spelling", writerFindsAFileInAnotherSpelling},
        {"cli-sync", cliSync},
        {"cli-scan", [] { cliScanConsolidation(false); }},
        {"cli-scan-spellings", [] { cliScanConsolidation(true); }},
        {"cli-scan-damaged", cliScanDamagedCopy},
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
