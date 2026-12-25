// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/duplicate_cue_shift.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "scratch_path.hpp"

#include "nothing_else_running.hpp"

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;
namespace ol = seabass::infrastructure::onelibrary;

namespace
{

int failures = 0;

void fail(const std::string &caseName, const std::string &what)
{
    std::cerr << "FAIL case " << caseName << ": " << what << "\n";
    ++failures;
}

const char *const File = "beats-C-badcrc-44100.mp3";
const char *const TwinFile = "beats-A-notag-44100.mp3";

struct Stick
{
    fs::path root;
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    QString pioneerQ() const { return pathToQString(root / "PIONEER"); }
    QString engineQ() const { return pathToQString(root / "Engine Library"); }
    std::string libraryDb() const { return pathToUtf8(root / "PIONEER" / "rekordbox" / "exportLibrary.db"); }
};

Stick freshStick(const std::string &name)
{
    Stick stick{testing::scratchRoot() / ("seabass_cleanup_shared_analysis_file_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root.parent_path());
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "cue-offsets" / "stick", stick.root,
             fs::copy_options::recursive);
    return stick;
}

std::optional<Track> rekordboxRowOf(const Stick &stick, const char *file)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    auto rows = reader.readTracks();
    reader.fillCues(rows);
    for (auto &row : rows) {
        if (pathFromUtf8(row.filePath).filename() == pathFromUtf8(file)) {
            return row;
        }
    }
    return std::nullopt;
}

std::vector<Track> cleanupScan(const Stick &stick)
{
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("engine", pathToUtf8(stick.root / "Engine Library"));
    application::CancellationToken token;
    auto read = readAllStickCatalogs(stick.pioneer(), application::NullProgressReporter::instance(), token);
    auto scan = application::collapseForCleanupScan(read.catalogs, read.failed, {});
    return scan.collapsedAcrossCatalogs ? std::move(scan.rows) : std::vector<Track>{};
}

std::optional<Track> scannedCopy(const std::vector<Track> &rows, const char *file)
{
    for (const auto &row : rows) {
        if (pathFromUtf8(row.filePath).filename() == pathFromUtf8(file)) {
            return row;
        }
    }
    return std::nullopt;
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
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

// SQL on the scratch stick's own copy of the library, never the fixture's.
void exec(const Stick &stick, const std::string &sql)
{
    const ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/false);
    db.exec(ol::oneLibraryKeyPragma(stick.libraryDb()));
    db.exec(sql);
}


const char *const ThirdFile = "beats-D-lame-44100.mp3";

CuePoint hot(int pad, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

bool hasCue(const std::vector<CuePoint> &cues, const CuePoint &want)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == want.kind && c.hotCueNumber == want.hotCueNumber && std::abs(c.positionMs - want.positionMs) < 2.0;
    });
}

std::string fileName(const std::string &path)
{
    return pathToUtf8(pathFromUtf8(path).filename());
}

// A copy of a row's analysis files at a path of their own, which the
// OneLibrary row `contentId` is pointed at: the two rows of that file name
// different analysis files from then on.
void ownAnalysisFile(const Stick &stick, const std::string &analysisFile, const std::string &folder,
                     const std::string &contentId)
{
    const fs::path from = stick.root / pathFromUtf8(analysisFile.substr(1)).parent_path();
    const fs::path to = stick.root / "PIONEER" / "USBANLZ" / "P466" / folder;
    fs::create_directories(to);
    for (const char *ext : {"DAT", "EXT", "2EX"}) {
        std::error_code ec;
        fs::copy_file(from / (std::string("ANLZ0000.") + ext), to / (std::string("ANLZ0000.") + ext),
                      fs::copy_options::overwrite_existing, ec);
    }
    exec(stick, "UPDATE content SET analysisDataFilePath = '/PIONEER/USBANLZ/P466/" + folder
                    + "/ANLZ0000.DAT' WHERE content_id = " + contentId);
}

void writeCues(const Stick &stick, const std::string &analysisFile, std::vector<CuePoint> cues, const CuePoint &extra)
{
    cues.push_back(extra);
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(analysisFile, cues);
}

// Three pads the kept copy does not use.
std::vector<int> freePads(const std::vector<CuePoint> &cues)
{
    std::vector<int> pads;
    for (int pad = 8; pad >= 1 && pads.size() < 3; --pad) {
        if (std::none_of(cues.begin(), cues.end(),
                         [&](const CuePoint &c) { return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad; })) {
            pads.push_back(pad);
        }
    }
    return pads;
}

std::vector<CuePoint> tableCues(const Stick &stick, const std::string &contentId)
{
    std::vector<CuePoint> cues;
    ol::OneLibraryCueWriter writer(stick.pioneer());
    for (const auto &entry : writer.cueTableOf(std::stoll(contentId))) {
        if (entry.understood()) {
            cues.push_back(entry.cue);
        }
    }
    return cues;
}

// The kept copy K (both of its rows on one analysis file unless `keptApart`),
// removed copy A with x in its export.pdb file and z in the OneLibrary
// row's own file, and with `withB` copy B, rekordbox only, with y.
// Clean Up keeps K. Every cue each library ends up holding for K is checked
// against `expect`, in the export.pdb row's analysis file and OneLibrary's
// cue table.
struct Expect
{
    bool xInPdb, yInPdb, zInPdb, xInPlus, yInPlus, zInPlus;
};

void runCase(const std::string &caseName, bool withB, bool keptApart, const Expect &want)
{
    const Stick stick = freshStick(caseName);
    const auto rows0 = cleanupScan(stick);
    const auto k0 = scannedCopy(rows0, File);
    const auto a0 = scannedCopy(rows0, TwinFile);
    const auto b0 = scannedCopy(rows0, ThirdFile);
    const auto kRow = rekordboxRowOf(stick, File);
    const auto aRow = rekordboxRowOf(stick, TwinFile);
    const auto bRow = rekordboxRowOf(stick, ThirdFile);
    if (!k0 || !a0 || !b0 || !kRow || !aRow || !bRow || domain::rowIdIn(*k0, "onelibrary").empty()
        || domain::rowIdIn(*a0, "onelibrary").empty() || domain::rowIdIn(*b0, "onelibrary").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return;
    }
    if (k0->pioneerRowsShareAnalysisFile != std::optional<bool>(true)) {
        fail(caseName, "the scan did not find the kept copy's two rows on one analysis file");
        return;
    }
    const std::vector<int> pads = freePads(kRow->cues);
    if (pads.size() < 3) {
        fail(caseName, "the kept copy has no three free pads");
        return;
    }
    const CuePoint x = hot(pads[0], 9000.0);
    const CuePoint y = hot(pads[1], 12000.0);
    const CuePoint z = hot(pads[2], 15000.0);

    const std::string keptPlus = domain::rowIdIn(*k0, "onelibrary");
    ownAnalysisFile(stick, aRow->analysisFile, "0000000A", domain::rowIdIn(*a0, "onelibrary"));
    writeCues(stick, aRow->analysisFile, aRow->cues, x);
    writeCues(stick, "/PIONEER/USBANLZ/P466/0000000A/ANLZ0000.DAT", aRow->cues, z);
    if (keptApart) {
        ownAnalysisFile(stick, kRow->analysisFile, "0000000C", keptPlus);
    }
    if (withB) {
        writeCues(stick, bRow->analysisFile, bRow->cues, y);
        // B out of OneLibrary: its row and every row naming it.
        const std::string bId = domain::rowIdIn(*b0, "onelibrary");
        const ol::SqlCipherLibrary lib;
        ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/false);
        db.exec(ol::oneLibraryKeyPragma(stick.libraryDb()));
        std::vector<std::string> naming;
        ol::SqlCipherStatement tables(db, "SELECT m.name FROM sqlite_master m, pragma_table_info(m.name) c WHERE "
                                          "m.type = 'table' AND m.name != 'content' AND c.name = 'content_id'");
        while (tables.step()) {
            naming.push_back(tables.columnText(0));
        }
        for (const std::string &table : naming) {
            db.exec("DELETE FROM " + table + " WHERE content_id = " + bId);
        }
        db.exec("DELETE FROM content WHERE content_id = " + bId);
        db.exec("UPDATE property SET numberOfContents = numberOfContents - 1");
    }

    const auto rows = cleanupScan(stick);
    const auto k = scannedCopy(rows, File);
    const auto a = scannedCopy(rows, TwinFile);
    const auto b = scannedCopy(rows, ThirdFile);
    if (!k || !a || (withB && (!b || !domain::rowIdIn(*b, "onelibrary").empty()))) {
        fail(caseName, "the scan after the set-up lost a copy, or B is still in OneLibrary");
        return;
    }
    if (k->pioneerRowsShareAnalysisFile != std::optional<bool>(!keptApart)) {
        fail(caseName, "the scan's answer on the kept copy's analysis file is not the set-up's");
        return;
    }
    domain::DuplicateCleanupPlan plan;
    plan.survivor = *k;
    plan.toRemove = {*a};
    if (withB) {
        plan.toRemove.push_back(*b);
    }
    plan.group.tracks = {*k};
    plan.group.tracks.insert(plan.group.tracks.end(), plan.toRemove.begin(), plan.toRemove.end());
    plan.removedShiftMs.assign(plan.toRemove.size(), 0.0);
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");

    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString() + " "
                           + result.notes.join(QLatin1Char(' ')).toStdString());
        return;
    }
    const auto after = rekordboxRowOf(stick, File);
    const std::vector<CuePoint> pdb = after ? after->cues : std::vector<CuePoint>{};
    const std::vector<CuePoint> plus = tableCues(stick, keptPlus);
    const auto say = [&](const char *name, const CuePoint &cue) {
        return std::string(" ") + name + (hasCue(pdb, cue) ? "+" : "-") + "/" + (hasCue(plus, cue) ? "+" : "-");
    };
    std::cout << "case " << caseName << ": export.pdb file / OneLibrary table:" << say("x", x) << say("y", y)
              << say("z", z) << "\n";
    const auto expect = [&](const char *name, const std::vector<CuePoint> &in, const CuePoint &cue, bool wanted,
                            const char *where) {
        if (hasCue(in, cue) != wanted) {
            fail(caseName, std::string(name) + (wanted ? " is missing from " : " should not be in ") + where);
        }
    };
    expect("x", pdb, x, want.xInPdb, "the kept export.pdb row's analysis file");
    expect("y", pdb, y, want.yInPdb, "the kept export.pdb row's analysis file");
    expect("z", pdb, z, want.zInPdb, "the kept export.pdb row's analysis file");
    expect("x", plus, x, want.xInPlus, "the kept OneLibrary row's cue table");
    expect("y", plus, y, want.yInPlus, "the kept OneLibrary row's cue table");
    expect("z", plus, z, want.zInPlus, "the kept OneLibrary row's cue table");
}

CuePoint memoryAt(double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = ms;
    return cue;
}

CuePoint loopAt(double ms, double endMs)
{
    CuePoint cue = memoryAt(ms);
    cue.isLoop = true;
    cue.loopEndMs = endMs;
    return cue;
}

// How many of `cues` are `want`'s kind (memory cue, loop) within 50 ms of it.
int countNear(const std::vector<CuePoint> &cues, const CuePoint &want)
{
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Memory && c.isLoop == want.isLoop
            && std::abs(c.positionMs - want.positionMs) < 50.0
            && (!want.isLoop || std::abs(c.loopEndMs - want.loopEndMs) < 50.0);
    }));
}

// The kept copy K on one analysis file, removed copy A with its OneLibrary
// row on a file of its own; `pdbCues` added to A's export.pdb file and
// `plusCues` to its OneLibrary file. Cleaned with A's cues moved by
// `shiftMs`. The kept copy's cues in both libraries after, through `check`.
template<typename Check>
void removedCopyCase(const std::string &caseName, const std::vector<CuePoint> &pdbCues,
                     const std::vector<CuePoint> &plusCues, double shiftMs, Check check)
{
    const Stick stick = freshStick(caseName);
    const auto rows0 = cleanupScan(stick);
    const auto a0 = scannedCopy(rows0, TwinFile);
    const auto aRow = rekordboxRowOf(stick, TwinFile);
    if (!a0 || !aRow || domain::rowIdIn(*a0, "onelibrary").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return;
    }
    ownAnalysisFile(stick, aRow->analysisFile, "0000000A", domain::rowIdIn(*a0, "onelibrary"));
    std::vector<CuePoint> pdb = aRow->cues;
    pdb.insert(pdb.end(), pdbCues.begin(), pdbCues.end());
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(aRow->analysisFile, pdb);
    std::vector<CuePoint> plus = aRow->cues;
    plus.insert(plus.end(), plusCues.begin(), plusCues.end());
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer())
        .writeCuesToAnalysisFile("/PIONEER/USBANLZ/P466/0000000A/ANLZ0000.DAT", plus);

    const auto rows = cleanupScan(stick);
    const auto k = scannedCopy(rows, File);
    const auto a = scannedCopy(rows, TwinFile);
    if (!k || !a || k->pioneerRowsShareAnalysisFile != std::optional<bool>(true)) {
        fail(caseName, "the scan after the set-up lost a copy, or the kept copy's rows are not on one file");
        return;
    }
    domain::DuplicateCleanupPlan plan;
    plan.survivor = *k;
    plan.toRemove = {*a};
    plan.group.tracks = {*k, *a};
    plan.removedShiftMs = {shiftMs};
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");
    const std::string keptPlus = domain::rowIdIn(*k, "onelibrary");
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
        return;
    }
    const auto after = rekordboxRowOf(stick, File);
    check(after ? after->cues : std::vector<CuePoint>{}, tableCues(stick, keptPlus), *k);
}

// A memory cue and a loop that the removed copy's two libraries hold a few
// ms apart, the copy 250 ms off the kept one: one of each at the end.
void shiftedCase()
{
    const std::string caseName = "shifted";
    const double shift = 250.0;
    const CuePoint memory = memoryAt(10500.0);
    const CuePoint loop = loopAt(13500.0, 14500.0);
    removedCopyCase(caseName, {memory, loop}, {memoryAt(10503.0), loopAt(13504.0, 14503.0)}, shift,
                    [&](const std::vector<CuePoint> &pdb, const std::vector<CuePoint> &plus, const Track &kept) {
                        const auto moved = domain::movedCues({memory, loop}, shift, kept.durationSeconds).cues;
                        if (moved.size() != 2) {
                            fail(caseName, "the memory cue and the loop do not fit on the kept copy once moved");
                            return;
                        }
                        const int pdbMemory = countNear(pdb, moved[0]), pdbLoop = countNear(pdb, moved[1]);
                        const int plusMemory = countNear(plus, moved[0]), plusLoop = countNear(plus, moved[1]);
                        std::cout << "case shifted: memory cue at " << moved[0].positionMs << " ms x" << pdbMemory
                                  << " in export.pdb, x" << plusMemory << " in OneLibrary; loop at "
                                  << moved[1].positionMs << " ms x" << pdbLoop << " / x" << plusLoop << "\n";
                        if (pdbMemory != 1 || plusMemory != 1) {
                            fail(caseName, "not exactly one memory cue in each library");
                        }
                        if (pdbLoop != 1 || plusLoop != 1) {
                            fail(caseName, "not exactly one loop in each library");
                        }
                    });
}

// The removed copy's export.pdb and OneLibrary rows hold different cues on
// one pad: export.pdb's ends up in both libraries.
void padCase()
{
    const std::string caseName = "pad";
    const Stick probe = freshStick(caseName + "_probe");
    const auto kRow = rekordboxRowOf(probe, File);
    std::error_code ec;
    fs::remove_all(probe.root, ec);
    const std::vector<int> pads = kRow ? freePads(kRow->cues) : std::vector<int>{};
    if (pads.empty()) {
        fail(caseName, "the kept copy has no free pad");
        return;
    }
    const CuePoint pdbCue = hot(pads[0], 9000.0);
    const CuePoint plusCue = hot(pads[0], 15000.0);
    removedCopyCase(caseName, {pdbCue}, {plusCue}, 0.0,
                    [&](const std::vector<CuePoint> &pdb, const std::vector<CuePoint> &plus, const Track &) {
                        std::cout << "case pad: pad " << pads[0] << ": export.pdb's cue "
                                  << (hasCue(pdb, pdbCue) ? "+" : "-") << "/" << (hasCue(plus, pdbCue) ? "+" : "-")
                                  << ", OneLibrary's " << (hasCue(pdb, plusCue) ? "+" : "-") << "/"
                                  << (hasCue(plus, plusCue) ? "+" : "-") << "\n";
                        if (!hasCue(pdb, pdbCue) || !hasCue(plus, pdbCue)) {
                            fail(caseName, "export.pdb's cue on the pad is not in both libraries");
                        }
                        if (hasCue(pdb, plusCue) || hasCue(plus, plusCue)) {
                            fail(caseName, "OneLibrary's cue on the pad took it in a library");
                        }
                    });
}

// Domain only: a kept copy whose rows the scan could not compare keeps
// each library's own list (condition 2).
void untoldCase()
{
    const std::string caseName = "untold";
    domain::DuplicateCleanupPlan plan;
    plan.survivor.catalogRows = {domain::CatalogRowRef{"rekordbox", "1", {}}, domain::CatalogRowRef{"onelibrary", "1", {}}};
    Track removed;
    removed.catalogRows = {domain::CatalogRowRef{"rekordbox", "2", {hot(3, 9000.0)}},
                           domain::CatalogRowRef{"onelibrary", "2", {hot(4, 15000.0)}}};
    plan.toRemove = {removed};
    plan.removedShiftMs = {0.0};
    plan.survivor.durationSeconds = removed.durationSeconds = 60.0;
    const auto plus = domain::mergedCuesFor(plan, "onelibrary");
    if (!domain::cueSourceUntold(plan.survivor) || hasCue(plus, hot(3, 9000.0)) || !hasCue(plus, hot(4, 15000.0))) {
        fail(caseName, "an untold kept copy did not keep OneLibrary's own list");
    }
    plan.survivor.pioneerRowsShareAnalysisFile = true;
    const auto shared = domain::mergedCuesFor(plan, "onelibrary");
    if (domain::cueSourceUntold(plan.survivor) || !hasCue(shared, hot(3, 9000.0)) || !hasCue(shared, hot(4, 15000.0))
        || domain::mergedCuesFor(plan, "rekordbox").size() != shared.size()) {
        fail(caseName, "a kept copy on one analysis file did not get one list for both libraries");
    }
    // Said to share a file it has one row for: the row it has, no crash.
    // Its one row alone in its storage, so a read past it is a read past
    // what the vector holds.
    domain::DuplicateCleanupPlan oneRow = plan;
    oneRow.survivor.catalogRows = {domain::CatalogRowRef{"rekordbox", "1", {hot(1, 1000.0)}}};
    oneRow.survivor.catalogRows.shrink_to_fit();
    const auto alone = domain::mergedCuesFor(oneRow, "rekordbox");
    if (!hasCue(alone, hot(1, 1000.0)) || !hasCue(alone, hot(3, 9000.0)) || !hasCue(alone, hot(4, 15000.0))) {
        fail(caseName, "a kept copy with one row said to share a file did not keep its row and get both removed rows");
    }
    std::cout << "case untold: OneLibrary " << plus.size() << " cue(s) untold, " << shared.size() << " shared, "
              << alone.size() << " for a kept copy with one row\n";
}

}  // namespace

// #466: Clean Up keeps a copy whose export.pdb and OneLibrary rows name one
// analysis file. Each library's write replaces that file's cues whole, so
// both must write the same union of what the removed copies carry, or the
// one written last drops the other's.
//
// Cases (argv[1]), on a copy of the cue-offsets fixture stick:
//   three   A has x in export.pdb and z in OneLibrary (on a file of its own),
//           B is in rekordbox only with y: x, y and z all in the shared file
//           and in OneLibrary's cue table
//   two     the same without B: x and z in both
//   apart   the kept copy's rows name different files: each library keeps
//           its own, x in export.pdb only and z in OneLibrary only
//   apartb  apart with B too: B's y reaches both libraries (#464), x stays
//           in export.pdb only and z in OneLibrary only
//   shifted A's two libraries hold a memory cue and a loop a few ms apart,
//           A 250 ms off K: exactly one of each in both libraries
//   pad     A's export.pdb and OneLibrary rows hold different cues on one
//           pad: export.pdb's in both libraries
//   untold  domain: a kept copy the scan could not compare keeps today's
//           rule; one said to share a file with one row keeps that row
int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "cleanup_shared_analysis_file_home";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    const std::string which = argc >= 2 ? argv[1] : "";
    if (which == "three") {
        runCase(which, true, false, {true, true, true, true, true, true});
    } else if (which == "two") {
        runCase(which, false, false, {true, false, true, true, false, true});
    } else if (which == "apart") {
        runCase(which, false, true, {true, false, false, false, false, true});
    } else if (which == "apartb") {
        runCase(which, true, true, {true, true, false, false, true, true});
    } else if (which == "shifted") {
        shiftedCase();
    } else if (which == "pad") {
        padCase();
    } else if (which == "untold") {
        untoldCase();
    } else {
        std::cerr << "usage: cleanup_shared_analysis_file_test three|two|apart|apartb|shifted|pad|untold\n";
        return 2;
    }
    return failures ? 1 : 0;
}
