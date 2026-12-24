// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Bug #464: Clean Up removes a copy that has an export.pdb row and no
// OneLibrary row. The kept copy's OneLibrary row takes from it what
// export.pdb's takes: its cues, and its tempo, key and cover only where the
// row has none at Save, and its plays added onto the count the row has at
// Save. Need is OneLibrary's own: a kept copy whose export.pdb row has a
// tempo still gets one in OneLibrary when its row there has none.
//
// On the cue-offsets fixture stick, a copy of it, folded by Clean Up's scan.
// In cues, fields and tempo the removed copy's OneLibrary row is taken out
// of the plan; unlisted takes it out of the library itself.
//
// Cases (argv[1]):
//   cues    the removed copy's export.pdb row holds a cue the kept one lacks:
//           it reaches OneLibrary's cue table of the kept row too, after the
//           export.pdb write has put it in the shared analysis file
//   fields  the kept OneLibrary row has no tempo, key or cover: it takes the
//           removed copy's; a tempo set there after the scan stays; its play
//           count is the plan's, as export.pdb's is
//   tempo   the kept row has no tempo in OneLibrary but one in export.pdb:
//           OneLibrary's own row decides, and it takes the removed copy's
//   unlisted the removed copy's OneLibrary row is deleted from the scratch
//           library before the scan, and the real scan and planner make the
//           plan: its cue reaches the kept OneLibrary row's cue table, and
//           its tempo the row's empty tempo

#include <QCoreApplication>
#include <QString>

#include <algorithm>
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
    Stick stick{testing::scratchRoot() / ("seabass_cleanup_onelibrary_kept_row_" + name)};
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

// The plan Clean Up's page makes for the two copies, the removed one not
// listed by OneLibrary.
domain::DuplicateCleanupPlan planWithoutTwinInOneLibrary(const Track &survivor, Track doomed)
{
    doomed.catalogRows.erase(std::remove_if(doomed.catalogRows.begin(), doomed.catalogRows.end(),
                                            [](const domain::CatalogRowRef &r) { return r.format == "onelibrary"; }),
                             doomed.catalogRows.end());
    domain::DuplicateCleanupPlan plan;
    plan.survivor = survivor;
    plan.toRemove = {doomed};
    plan.group.tracks = {survivor, doomed};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");
    return plan;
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

// The fixture's content table is a trimmed one, without the columns a
// player's library keeps tempo, key, cover and plays in: given them here,
// on the scratch copy, as a real exportLibrary.db has them.
void giveFullColumns(const Stick &stick)
{
    for (const char *column : {"bpmx100", "key_id", "image_id", "djPlayCount"}) {
        try {
            exec(stick, std::string("ALTER TABLE content ADD COLUMN ") + column + " INTEGER");
        } catch (const std::exception &) {
            // already there
        }
    }
    exec(stick, "CREATE TABLE IF NOT EXISTS key (key_id INTEGER PRIMARY KEY, name VARCHAR(255))");
    exec(stick, "CREATE TABLE IF NOT EXISTS image (image_id INTEGER PRIMARY KEY, path VARCHAR(255))");
}

std::string text(const Stick &stick, const std::string &sql)
{
    const ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(stick.libraryDb()));
    ol::SqlCipherStatement read(db, sql);
    return read.step() && !read.columnIsNull(0) ? read.columnText(0) : std::string("NULL");
}

void cuesCase()
{
    const std::string caseName = "cues";
    const Stick stick = freshStick(caseName);
    const auto kept = rekordboxRowOf(stick, File);
    const auto twin = rekordboxRowOf(stick, TwinFile);
    if (!kept || !twin) {
        fail(caseName, "the fixture rows are missing");
        return;
    }
    // The removed copy's export.pdb row gets a hot cue on a pad the kept
    // copy does not use.
    int pad = 0;
    for (int p = 8; p >= 1 && pad == 0; --p) {
        if (std::none_of(kept->cues.begin(), kept->cues.end(),
                         [p](const CuePoint &c) { return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == p; })) {
            pad = p;
        }
    }
    std::vector<CuePoint> cues = kept->cues;
    CuePoint extra;
    extra.kind = CuePoint::Kind::Hot;
    extra.hotCueNumber = pad;
    extra.positionMs = 9000.0;
    cues.push_back(extra);
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(twin->analysisFile, cues);

    const auto rows = cleanupScan(stick);
    const auto survivor = scannedCopy(rows, File);
    const auto doomed = scannedCopy(rows, TwinFile);
    if (!survivor || !doomed || domain::rowIdIn(*survivor, "onelibrary").empty() || domain::rowIdIn(*doomed, "rekordbox").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return;
    }
    const auto plan = planWithoutTwinInOneLibrary(*survivor, *doomed);
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
        return;
    }
    ol::OneLibraryCueWriter writer(stick.pioneer());
    const auto table = writer.cueTableOf(std::stoll(domain::rowIdIn(*survivor, "onelibrary")));
    const bool inTable = std::any_of(table.begin(), table.end(), [&](const domain::CueTableEntry &e) {
        return e.understood() && e.cue.kind == CuePoint::Kind::Hot && e.cue.hotCueNumber == pad
            && std::abs(e.cue.positionMs - 9000.0) < 2.0;
    });
    const auto after = rekordboxRowOf(stick, File);
    const bool inPdb = after && std::any_of(after->cues.begin(), after->cues.end(), [&](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad;
    });
    std::cout << "case cues: pad " << pad << (inPdb ? " in" : " NOT in") << " export.pdb's analysis file,"
              << (inTable ? " in" : " NOT in") << " OneLibrary's cue table (" << table.size() << " rows)\n";
    if (!inPdb) {
        fail(caseName, "the removed copy's cue did not reach the kept export.pdb row");
    }
    if (!inTable) {
        fail(caseName, "the removed copy's cue did not reach OneLibrary's cue table of the kept row");
    }
}

void fieldsCase()
{
    const std::string caseName = "fields";
    const Stick stick = freshStick(caseName);
    // The kept copy's OneLibrary row with no tempo, key or cover, and two
    // plays; its export.pdb row keeps its own tempo.
    const auto rows0 = cleanupScan(stick);
    const auto survivor0 = scannedCopy(rows0, File);
    if (!survivor0 || domain::rowIdIn(*survivor0, "onelibrary").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return;
    }
    const std::string id = domain::rowIdIn(*survivor0, "onelibrary");
    giveFullColumns(stick);
    exec(stick, "UPDATE content SET bpmx100 = 0, key_id = NULL, image_id = NULL, djPlayCount = 2 WHERE content_id = "
                    + id);
    // A cover on the stick for the removed copy.
    const fs::path cover = stick.root / "PIONEER" / "Artwork" / "00001" / "a464.jpg";
    fs::create_directories(cover.parent_path());
    std::ofstream(cover, std::ios::binary) << "\xFF\xD8\xFF\xD9";

    const auto rows = cleanupScan(stick);
    auto survivor = scannedCopy(rows, File);
    auto doomed = scannedCopy(rows, TwinFile);
    if (!survivor || !doomed || domain::rowIdIn(*doomed, "rekordbox").empty()) {
        fail(caseName, "the scan lost the fixture's tracks");
        return;
    }
    // What the removed copy's export.pdb row gives, as the plan carries it.
    for (auto &ref : doomed->catalogRows) {
        if (ref.format == "rekordbox") {
            ref.bpm = 123.45;
        }
    }
    doomed->key = "Am";
    doomed->artworkPath = pathToUtf8(cover);
    doomed->playCount = 3;
    auto plan = planWithoutTwinInOneLibrary(*survivor, *doomed);
    plan.playCountForSurvivor = survivor->playCount.value_or(0) + 3;

    // After the scan: a DJ sets the tempo in OneLibrary, and plays the track.
    exec(stick, "UPDATE content SET bpmx100 = 12800, djPlayCount = 4 WHERE content_id = " + id);

    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
        return;
    }
    const std::string where = " FROM content c LEFT JOIN key k ON k.key_id = c.key_id LEFT JOIN image i ON "
                              "i.image_id = c.image_id WHERE c.content_id = " + id;
    const std::string bpm = text(stick, "SELECT c.bpmx100" + where);
    const std::string key = text(stick, "SELECT k.name" + where);
    const std::string image = text(stick, "SELECT i.path" + where);
    const std::string plays = text(stick, "SELECT c.djPlayCount" + where);
    std::cout << "case fields: bpmx100 " << bpm << ", key " << key << ", image " << image << ", plays " << plays
              << "\n";
    if (bpm != "12800") {
        fail(caseName, "the tempo the DJ set after the scan was replaced: " + bpm);
    }
    if (key != "Am") {
        fail(caseName, "the kept OneLibrary row did not take the removed copy's key: " + key);
    }
    if (image != "/PIONEER/Artwork/00001/a464.jpg") {
        fail(caseName, "the kept OneLibrary row did not take the removed copy's cover: " + image);
    }
    if (plays != std::to_string(*plan.playCountForSurvivor)) {
        fail(caseName, "the play count is not the plan's " + std::to_string(*plan.playCountForSurvivor)
                           + ", as export.pdb's: " + plays);
    }
}

// The tempo alone: a kept row with none in OneLibrary takes the removed
// copy's, though its export.pdb row has one (need is OneLibrary's own).
void tempoCase()
{
    const std::string caseName = "tempo";
    const Stick stick = freshStick(caseName);
    const auto rows0 = cleanupScan(stick);
    const auto survivor0 = scannedCopy(rows0, File);
    if (!survivor0 || domain::rowIdIn(*survivor0, "onelibrary").empty() || survivor0->bpm <= 0.0) {
        fail(caseName, "the scan did not fold the fixture's tracks, or the kept copy has no export.pdb tempo");
        return;
    }
    const std::string id = domain::rowIdIn(*survivor0, "onelibrary");
    giveFullColumns(stick);
    exec(stick, "UPDATE content SET bpmx100 = NULL WHERE content_id = " + id);
    const auto rows = cleanupScan(stick);
    auto survivor = scannedCopy(rows, File);
    auto doomed = scannedCopy(rows, TwinFile);
    if (!survivor || !doomed) {
        fail(caseName, "the scan lost the fixture's tracks");
        return;
    }
    for (auto &ref : doomed->catalogRows) {
        if (ref.format == "rekordbox") {
            ref.bpm = 123.45;
        }
    }
    const auto plan = planWithoutTwinInOneLibrary(*survivor, *doomed);
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    const std::string bpm = text(stick, "SELECT bpmx100 FROM content WHERE content_id = " + id);
    std::cout << "case tempo: bpmx100 " << bpm << "\n";
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
    }
    if (bpm != "12345") {
        fail(caseName, "the kept OneLibrary row with no tempo did not take the removed copy's: " + bpm);
    }
}

// The copies the real scan folds, planned by Clean Up's own planner, the
// two lined up (the fixture's tracks are one beat file in two cuts).
domain::DuplicateCleanupPlan realPlan(const Stick &stick)
{
    const auto rows = cleanupScan(stick);
    domain::DuplicateGroup group;
    for (const char *file : {File, TwinFile}) {
        if (const auto copy = scannedCopy(rows, file)) {
            group.tracks.push_back(*copy);
        }
    }
    group.cueShiftsMeasured = true;
    group.cueShifts.assign(group.tracks.size(), domain::DuplicateGroup::CueShift{0, 0.0});
    return domain::DuplicateCleanupPlanner::plan(group);
}

void unlistedCase()
{
    const std::string caseName = "unlisted";
    const Stick stick = freshStick(caseName);
    giveFullColumns(stick);
    // Which copy the planner removes, and a cue on a free pad on it.
    const auto first = realPlan(stick);
    if (first.toRemove.size() != 1 || domain::rowIdIn(first.toRemove[0], "onelibrary").empty()
        || domain::rowIdIn(first.survivor, "onelibrary").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return;
    }
    const Track removed = first.toRemove[0];
    const std::string keptId = domain::rowIdIn(first.survivor, "onelibrary");
    const std::string removedId = domain::rowIdIn(removed, "onelibrary");
    const auto keptRow = rekordboxRowOf(stick, pathToUtf8(pathFromUtf8(first.survivor.filePath).filename()).c_str());
    const auto removedRow = rekordboxRowOf(stick, pathToUtf8(pathFromUtf8(removed.filePath).filename()).c_str());
    if (!keptRow || !removedRow || keptRow->analysisFile == removedRow->analysisFile) {
        fail(caseName, "the copies' export.pdb rows are missing or share an analysis file");
        return;
    }
    int pad = 0;
    for (int p = 8; p >= 1 && pad == 0; --p) {
        if (std::none_of(keptRow->cues.begin(), keptRow->cues.end(),
                         [p](const CuePoint &c) { return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == p; })) {
            pad = p;
        }
    }
    CuePoint extra;
    extra.kind = CuePoint::Kind::Hot;
    extra.hotCueNumber = pad;
    extra.positionMs = 9000.0;
    std::vector<CuePoint> cues = removedRow->cues;
    cues.push_back(extra);
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(removedRow->analysisFile,
                                                                                         cues);
    // The removed copy out of OneLibrary: its content row, every row naming
    // it, and the library's count of its tracks.
    {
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
            db.exec("DELETE FROM " + table + " WHERE content_id = " + removedId);
        }
        db.exec("DELETE FROM content WHERE content_id = " + removedId);
        db.exec("UPDATE property SET numberOfContents = numberOfContents - 1");
    }
    exec(stick, "UPDATE content SET bpmx100 = NULL WHERE content_id = " + keptId);

    const auto plan = realPlan(stick);
    if (plan.toRemove.size() != 1 || plan.toRemove[0].filePath != removed.filePath
        || !domain::rowIdIn(plan.toRemove[0], "onelibrary").empty()
        || domain::rowIdIn(plan.survivor, "onelibrary") != keptId) {
        fail(caseName, "the scan after the deletion did not give a removed copy without a OneLibrary row");
        return;
    }
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
        return;
    }
    ol::OneLibraryCueWriter writer(stick.pioneer());
    const auto table = writer.cueTableOf(std::stoll(keptId));
    const bool inTable = std::any_of(table.begin(), table.end(), [&](const domain::CueTableEntry &e) {
        return e.understood() && e.cue.kind == CuePoint::Kind::Hot && e.cue.hotCueNumber == pad
            && std::abs(e.cue.positionMs - 9000.0) < 2.0;
    });
    const std::string bpm = text(stick, "SELECT bpmx100 FROM content WHERE content_id = " + keptId);
    const std::string wanted = std::to_string(static_cast<long long>(removedRow->bpm * 100.0 + 0.5));
    std::cout << "case unlisted: pad " << pad << (inTable ? " in" : " NOT in") << " the kept OneLibrary row's cue "
              << "table, bpmx100 " << bpm << " (removed copy's " << wanted << ")\n";
    if (!inTable) {
        fail(caseName, "the cue of the copy OneLibrary does not list did not reach the kept row's cue table");
    }
    if (removedRow->bpm > 0.0 && bpm != wanted) {
        fail(caseName, "the kept OneLibrary row with no tempo did not take the unlisted copy's: " + bpm);
    }
    if (removedRow->bpm <= 0.0) {
        fail(caseName, "the removed copy has no export.pdb tempo to give, so the tempo was not tested");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "cleanup_onelibrary_kept_row_home";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    const std::string which = argc >= 2 ? argv[1] : "";
    if (which == "cues") {
        cuesCase();
    } else if (which == "fields") {
        fieldsCase();
    } else if (which == "tempo") {
        tempoCase();
    } else if (which == "unlisted") {
        unlistedCase();
    } else {
        std::cerr << "usage: cleanup_onelibrary_kept_row_test cues|fields|tempo|unlisted\n";
        return 2;
    }
    return failures ? 1 : 0;
}
