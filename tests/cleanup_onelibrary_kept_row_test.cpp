// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Bug #464: Clean Up removes a copy that has an export.pdb row and no
// OneLibrary row. The kept copy's OneLibrary row takes from it what
// export.pdb's takes: its cues; where the row has none at Save, the tempo,
// key and cover export.pdb's kept row ends up with, never a value of
// Engine's; its play count raised to the plan's total, never lowered.
//
// On the cue-offsets fixture stick, a copy of it, folded by Clean Up's scan.
// In most cases the removed copy's OneLibrary row is taken out of the plan;
// unlisted takes it out of the library itself.
//
// Cases (argv[1]):
//   cues      the removed copy's export.pdb row holds a cue the kept one
//             lacks: it reaches OneLibrary's cue table of the kept row too
//   enginepage the same from Engine's page, where no catalog's write is
//             the page's own for either Pioneer library
//   fields    the kept OneLibrary row has no tempo, key or cover: it takes
//             export.pdb's kept key and the cover the plan gives export.pdb;
//             a tempo set there after the scan stays, and plays counted
//             there after the scan are not lowered to the plan's total
//   tempo     the kept row has no tempo in OneLibrary, one in export.pdb, the
//             removed copy another: OneLibrary takes export.pdb's kept one;
//             its play count is raised to the plan's
//   engine    the removed copy's key and cover are Engine's, the cover on
//             this computer: the save goes through, and OneLibrary takes
//             neither
//   strangekey OneLibrary's key table has a column this build does not know:
//             the key is left out, the tempo still goes in, the save goes
//             through
//   spelling  the plan spells the kept file's path another way: the row is
//             written by its id all the same
//   badrow    the kept export.pdb row reads as damaged (tempo 1500, a key
//             that is not text): both left out, the save goes through
//   listed    the removed copy is listed in OneLibrary too: the kept row
//             still takes export.pdb's kept tempo and key
//   undo      Undo Last Save puts the kept OneLibrary row back as it was
//   unlisted  the removed copy's OneLibrary row is deleted from the scratch
//             library before the scan, and the real scan and planner make the
//             plan: its cue reaches the kept OneLibrary row's cue table, and
//             export.pdb's kept tempo the row's empty tempo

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
#include "gui/edit/changes/restore_backups_change.hpp"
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
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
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

// On the rekordbox page, or (enginePage) on Engine's, where export.pdb and
// OneLibrary are both written only as the per-catalog loop's secondaries.
void cuesCase(bool enginePage)
{
    const std::string caseName = enginePage ? "enginepage" : "cues";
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
    if (enginePage && (domain::rowIdIn(*survivor, "engine").empty() || domain::rowIdIn(*doomed, "engine").empty())) {
        fail(caseName, "the fixture's copies have no Engine rows");
        return;
    }
    const auto plan = planWithoutTwinInOneLibrary(*survivor, *doomed);
    const SaveLoopResult result =
        save(stick, {enginePage ? std::make_shared<CleanupGroupChange>(QStringLiteral("engine"), stick.engineQ(), plan, 1)
                                : std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                                       plan, 1)});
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
    std::cout << "case " << caseName << ": pad " << pad << (inPdb ? " in" : " NOT in") << " export.pdb's analysis file,"
              << (inTable ? " in" : " NOT in") << " OneLibrary's cue table (" << table.size() << " rows)\n";
    if (!inPdb) {
        fail(caseName, "the removed copy's cue did not reach the kept export.pdb row");
    }
    if (!inTable) {
        fail(caseName, "the removed copy's cue did not reach OneLibrary's cue table of the kept row");
    }
}

// The kept export.pdb row given a key where it has none, as Analyse again
// gives one, its tempo left as it is: a key for OneLibrary to take.
bool givePdbKey(const Stick &stick, const Track &pdbRow, const std::string &key)
{
    infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
    return writer.setTrackTempoAndKey(static_cast<uint32_t>(std::stoul(pdbRow.sourceId)),
                                      pdbRow.bpm > 0.0 ? pdbRow.bpm : 120.0, key)
        && writer.commit();
}

// A path below the stick's root as OneLibrary's tables store it: with
// forward slashes on Windows too.
std::string onStick(const Stick &stick, const std::string &path)
{
    const std::string root = pathToGenericUtf8(stick.root);
    const std::string whole = pathToGenericUtf8(pathFromUtf8(path));
    return whole.rfind(root, 0) == 0 ? whole.substr(root.size()) : whole;
}

std::string bpmx100Of(double bpm)
{
    return std::to_string(static_cast<long long>(bpm * 100.0 + 0.5));
}

// The kept copy's OneLibrary row cleared of tempo, key and cover, with
// `plays`; the content table given the columns first. Its id, empty when
// the scan did not fold the fixture.
std::string clearedKeptRow(const Stick &stick, const std::string &caseName, int plays)
{
    const auto rows = cleanupScan(stick);
    const auto survivor = scannedCopy(rows, File);
    if (!survivor || domain::rowIdIn(*survivor, "onelibrary").empty()) {
        fail(caseName, "the scan did not fold the fixture's tracks across rekordbox and OneLibrary");
        return {};
    }
    const std::string id = domain::rowIdIn(*survivor, "onelibrary");
    giveFullColumns(stick);
    exec(stick, "UPDATE content SET bpmx100 = NULL, key_id = NULL, image_id = NULL, djPlayCount = "
                    + std::to_string(plays) + " WHERE content_id = " + id);
    return id;
}

struct Fields
{
    std::string bpm, key, image, plays;
};

Fields fieldsOf(const Stick &stick, const std::string &id)
{
    const std::string where = " FROM content c LEFT JOIN key k ON k.key_id = c.key_id LEFT JOIN image i ON "
                              "i.image_id = c.image_id WHERE c.content_id = " + id;
    return {text(stick, "SELECT c.bpmx100" + where), text(stick, "SELECT k.name" + where),
            text(stick, "SELECT i.path" + where), text(stick, "SELECT c.djPlayCount" + where)};
}

// The scan after the set-up, planned with the removed copy out of
// OneLibrary. Nothing when the scan lost a copy.
std::optional<domain::DuplicateCleanupPlan> scannedPlan(const Stick &stick, const std::string &caseName)
{
    const auto rows = cleanupScan(stick);
    const auto survivor = scannedCopy(rows, File);
    const auto doomed = scannedCopy(rows, TwinFile);
    if (!survivor || !doomed || domain::rowIdIn(*doomed, "rekordbox").empty()) {
        fail(caseName, "the scan lost the fixture's tracks");
        return std::nullopt;
    }
    return planWithoutTwinInOneLibrary(*survivor, *doomed);
}

// The removed copy's rows in the plan, both of its places.
template<typename Edit>
void editRemoved(domain::DuplicateCleanupPlan &plan, Edit edit)
{
    edit(plan.toRemove[0]);
    edit(plan.group.tracks[1]);
}

bool cleaned(const std::string &caseName, const SaveLoopResult &result)
{
    if (!result.error.isEmpty() || result.appliedIds.size() != 1) {
        fail(caseName, "the group was not cleaned: " + result.error.toStdString());
        return false;
    }
    return true;
}

void fieldsCase()
{
    const std::string caseName = "fields";
    const Stick stick = freshStick(caseName);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (!keptPdb || !givePdbKey(stick, *keptPdb, "Am")) {
        fail(caseName, "the kept export.pdb row could not be given a key");
        return;
    }
    const std::string id = clearedKeptRow(stick, caseName, 2);
    if (id.empty()) {
        return;
    }
    // A cover on the stick, which the plan gives export.pdb's kept row from
    // the removed copy's export.pdb row.
    const fs::path cover = stick.root / "PIONEER" / "Artwork" / "00001" / "a464.jpg";
    fs::create_directories(cover.parent_path());
    std::ofstream(cover, std::ios::binary) << "\xFF\xD8\xFF\xD9";
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    editRemoved(*plan, [&](Track &doomed) {
        for (auto &ref : doomed.catalogRows) {
            ref.artworkPath = ref.format == "rekordbox" ? pathToUtf8(cover) : ref.artworkPath;
        }
    });
    plan->artworkPathForSurvivor = pathToUtf8(cover);
    plan->artworkDonorSourceId = plan->toRemove[0].sourceId;
    plan->playCountForSurvivor = 5;

    // After the scan: a DJ sets the tempo in OneLibrary, and plays the track.
    exec(stick, "UPDATE content SET bpmx100 = 12800, djPlayCount = 9 WHERE content_id = " + id);

    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    if (!cleaned(caseName, result)) {
        return;
    }
    const auto after = rekordboxRowOf(stick, File);
    const Fields got = fieldsOf(stick, id);
    const std::string wantImage = onStick(stick, keptPdb->artworkPath.empty() ? pathToUtf8(cover) : keptPdb->artworkPath);
    std::cout << "case fields: bpmx100 " << got.bpm << ", key " << got.key << " (export.pdb's "
              << (after ? after->key : "?") << "), image " << got.image << ", plays " << got.plays << "\n";
    if (got.bpm != "12800") {
        fail(caseName, "the tempo the DJ set after the scan was replaced: " + got.bpm);
    }
    if (!after || after->key.empty() || got.key != after->key) {
        fail(caseName, "the kept OneLibrary row did not take export.pdb's kept key: " + got.key);
    }
    if (got.image != wantImage) {
        fail(caseName, "the kept OneLibrary row did not take the cover export.pdb's kept row has: " + got.image);
    }
    if (got.plays != "9") {
        fail(caseName, "plays counted after the scan were lowered to the plan's 5: " + got.plays);
    }
}

// The kept row has no tempo in OneLibrary, one in export.pdb, and the
// removed copy another: export.pdb's kept tempo is the one (review M2).
void tempoCase()
{
    const std::string caseName = "tempo";
    const Stick stick = freshStick(caseName);
    const std::string id = clearedKeptRow(stick, caseName, 2);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (id.empty() || !keptPdb || keptPdb->bpm <= 0.0) {
        fail(caseName, "the kept copy has no export.pdb tempo");
        return;
    }
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    editRemoved(*plan, [](Track &doomed) {
        for (auto &ref : doomed.catalogRows) {
            ref.bpm = ref.format == "rekordbox" ? 123.45 : ref.bpm;
        }
    });
    plan->playCountForSurvivor = 5;
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    const auto after = rekordboxRowOf(stick, File);
    const Fields got = fieldsOf(stick, id);
    std::cout << "case tempo: bpmx100 " << got.bpm << " (export.pdb's kept " << (after ? bpmx100Of(after->bpm) : "?")
              << "), plays " << got.plays << "\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    if (!after || got.bpm != bpmx100Of(after->bpm) || got.bpm == "12345") {
        fail(caseName, "the kept OneLibrary row did not take export.pdb's kept tempo: " + got.bpm);
    }
    if (got.plays != "5") {
        fail(caseName, "the play count was not raised to the plan's 5: " + got.plays);
    }
}

// The removed copy's key and cover as the scan folds them from Engine,
// the cover a file on this computer (review M1).
void engineCase()
{
    const std::string caseName = "engine";
    const Stick stick = freshStick(caseName);
    const std::string id = clearedKeptRow(stick, caseName, 0);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (id.empty() || !keptPdb) {
        fail(caseName, "the fixture's kept copy is missing");
        return;
    }
    const fs::path cover = testing::scratchRoot() / "seabass_cleanup_onelibrary_engine_cover.jpg";
    std::ofstream(cover, std::ios::binary) << "\xFF\xD8\xFF\xD9";
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    editRemoved(*plan, [&](Track &doomed) {
        doomed.key = "Gm";
        doomed.artworkPath = pathToUtf8(cover);
    });
    plan->keyForSurvivor = "Gm";
    plan->keyDonorSourceId = plan->toRemove[0].sourceId;
    plan->artworkPathForSurvivor = pathToUtf8(cover);
    plan->artworkDonorSourceId = plan->toRemove[0].sourceId;
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    std::error_code ec;
    fs::remove(cover, ec);
    const auto after = rekordboxRowOf(stick, File);
    const Fields got = fieldsOf(stick, id);
    std::cout << "case engine: key " << got.key << " (export.pdb's " << (after ? after->key : "?") << "), image "
              << got.image << "\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    const std::string pdbKey = after && !after->key.empty() ? after->key : "NULL";
    if (got.key != pdbKey) {
        fail(caseName, "the kept OneLibrary row's key is not export.pdb's kept one: " + got.key);
    }
    const std::string pdbImage = after && !after->artworkPath.empty() ? onStick(stick, after->artworkPath) : "NULL";
    if (got.image != pdbImage) {
        fail(caseName, "the kept OneLibrary row's cover is not export.pdb's kept one: " + got.image);
    }
}

// A key table of another shape takes no row of ours (review S3).
void strangeKeyCase()
{
    const std::string caseName = "strangekey";
    const Stick stick = freshStick(caseName);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (!keptPdb || keptPdb->bpm <= 0.0 || !givePdbKey(stick, *keptPdb, "Am")) {
        fail(caseName, "the kept export.pdb row has no tempo or could not be given a key");
        return;
    }
    const std::string id = clearedKeptRow(stick, caseName, 0);
    if (id.empty()) {
        return;
    }
    exec(stick, "ALTER TABLE key ADD COLUMN strange464 INTEGER");
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    const Fields got = fieldsOf(stick, id);
    const std::string keyId = text(stick, "SELECT key_id FROM content WHERE content_id = " + id);
    std::cout << "case strangekey: key_id " << keyId << ", bpmx100 " << got.bpm << "\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    if (keyId != "NULL") {
        fail(caseName, "a key went into a key table this build does not know: key_id " + keyId);
    }
    if (got.bpm != bpmx100Of(keptPdb->bpm)) {
        fail(caseName, "the tempo did not go in beside the key left out: " + got.bpm);
    }
}

// The plan spells the kept file's path another way than OneLibrary stores
// it: the row is found by its id (review S2).
void spellingCase()
{
    const std::string caseName = "spelling";
    const Stick stick = freshStick(caseName);
    const std::string id = clearedKeptRow(stick, caseName, 0);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (id.empty() || !keptPdb || keptPdb->bpm <= 0.0) {
        fail(caseName, "the kept copy has no export.pdb tempo");
        return;
    }
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    const fs::path kept = pathFromUtf8(plan->survivor.filePath);
    plan->survivor.filePath = pathToUtf8(kept.parent_path() / "." / kept.filename());
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    const Fields got = fieldsOf(stick, id);
    std::cout << "case spelling: plan spells " << plan->survivor.filePath << ", bpmx100 " << got.bpm << "\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    if (got.bpm != bpmx100Of(keptPdb->bpm)) {
        fail(caseName, "the kept OneLibrary row was not written: " + got.bpm);
    }
}

// The kept export.pdb row as a damaged one reads: a tempo no content row
// holds and a key that is not text. Left out of OneLibrary, the save goes
// through.
void badRowCase()
{
    const std::string caseName = "badrow";
    const Stick stick = freshStick(caseName);
    const std::string id = clearedKeptRow(stick, caseName, 0);
    if (id.empty()) {
        return;
    }
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    for (auto &ref : plan->survivor.catalogRows) {
        if (ref.format == "rekordbox") {
            ref.bpm = 1500.0;
            ref.key = "\xFF\xFE";
        }
    }
    plan->group.tracks[0] = plan->survivor;
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    const Fields got = fieldsOf(stick, id);
    const std::string keyId = text(stick, "SELECT key_id FROM content WHERE content_id = " + id);
    std::cout << "case badrow: bpmx100 " << got.bpm << ", key_id " << keyId << "\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    if (got.bpm != "NULL" || keyId != "NULL") {
        fail(caseName, "a tempo or key no content row holds went into the kept OneLibrary row");
    }
}

// Every removed copy listed in OneLibrary too, the common case: the kept
// OneLibrary row still takes export.pdb's kept tempo and key.
void listedCase()
{
    const std::string caseName = "listed";
    const Stick stick = freshStick(caseName);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (!keptPdb || keptPdb->bpm <= 0.0 || !givePdbKey(stick, *keptPdb, "Am")) {
        fail(caseName, "the kept export.pdb row has no tempo or could not be given a key");
        return;
    }
    const std::string id = clearedKeptRow(stick, caseName, 0);
    if (id.empty()) {
        return;
    }
    const auto rows = cleanupScan(stick);
    const auto survivor = scannedCopy(rows, File);
    const auto doomed = scannedCopy(rows, TwinFile);
    if (!survivor || !doomed || domain::rowIdIn(*doomed, "onelibrary").empty()) {
        fail(caseName, "the removed copy is not listed in OneLibrary");
        return;
    }
    domain::DuplicateCleanupPlan plan;
    plan.survivor = *survivor;
    plan.toRemove = {*doomed};
    plan.group.tracks = {*survivor, *doomed};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1)});
    const auto after = rekordboxRowOf(stick, File);
    const Fields got = fieldsOf(stick, id);
    std::cout << "case listed: bpmx100 " << got.bpm << ", key " << got.key << " (export.pdb's "
              << (after ? bpmx100Of(after->bpm) + "/" + after->key : "?") << ")\n";
    if (!cleaned(caseName, result)) {
        return;
    }
    if (!after || got.bpm != bpmx100Of(after->bpm) || after->key.empty() || got.key != after->key) {
        fail(caseName, "the kept OneLibrary row did not take export.pdb's kept tempo and key");
    }
}

// Undo Last Save puts the kept OneLibrary row back.
void undoCase()
{
    const std::string caseName = "undo";
    const Stick stick = freshStick(caseName);
    const auto keptPdb = rekordboxRowOf(stick, File);
    if (!keptPdb || !givePdbKey(stick, *keptPdb, "Am")) {
        fail(caseName, "the kept export.pdb row could not be given a key");
        return;
    }
    const std::string id = clearedKeptRow(stick, caseName, 2);
    if (id.empty()) {
        return;
    }
    auto plan = scannedPlan(stick, caseName);
    if (!plan) {
        return;
    }
    plan->playCountForSurvivor = 5;
    const Fields before = fieldsOf(stick, id);
    const SaveLoopResult result =
        save(stick, {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), *plan, 1)});
    if (!cleaned(caseName, result)) {
        return;
    }
    const Fields saved = fieldsOf(stick, id);
    const SaveLoopResult undone = save(stick, {std::make_shared<RestoreBackupsChange>(result.backups)});
    const Fields back = fieldsOf(stick, id);
    std::cout << "case undo: before " << before.bpm << "/" << before.key << "/" << before.plays << ", saved "
              << saved.bpm << "/" << saved.key << "/" << saved.plays << ", undone " << back.bpm << "/" << back.key
              << "/" << back.plays << "\n";
    if (saved.bpm == before.bpm || saved.key == before.key || saved.plays == before.plays) {
        fail(caseName, "the save did not fill the kept OneLibrary row, so the undo was not tested");
    }
    if (!undone.error.isEmpty()) {
        fail(caseName, "Undo Last Save failed: " + undone.error.toStdString());
    }
    if (back.bpm != before.bpm || back.key != before.key || back.plays != before.plays) {
        fail(caseName, "Undo Last Save did not put the kept OneLibrary row back");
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
    const auto keptAfter = rekordboxRowOf(stick, pathToUtf8(pathFromUtf8(first.survivor.filePath).filename()).c_str());
    const std::string wanted = keptAfter ? bpmx100Of(keptAfter->bpm) : "?";
    std::cout << "case unlisted: pad " << pad << (inTable ? " in" : " NOT in") << " the kept OneLibrary row's cue "
              << "table, bpmx100 " << bpm << " (export.pdb's kept " << wanted << ")\n";
    if (!inTable) {
        fail(caseName, "the cue of the copy OneLibrary does not list did not reach the kept row's cue table");
    }
    if (!keptAfter || keptAfter->bpm <= 0.0) {
        fail(caseName, "the kept copy has no export.pdb tempo to give, so the tempo was not tested");
    } else if (bpm != wanted) {
        fail(caseName, "the kept OneLibrary row with no tempo did not take export.pdb's kept one: " + bpm);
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
        cuesCase(false);
    } else if (which == "enginepage") {
        cuesCase(true);
    } else if (which == "fields") {
        fieldsCase();
    } else if (which == "tempo") {
        tempoCase();
    } else if (which == "engine") {
        engineCase();
    } else if (which == "strangekey") {
        strangeKeyCase();
    } else if (which == "spelling") {
        spellingCase();
    } else if (which == "badrow") {
        badRowCase();
    } else if (which == "listed") {
        listedCase();
    } else if (which == "undo") {
        undoCase();
    } else if (which == "unlisted") {
        unlistedCase();
    } else {
        std::cerr << "usage: cleanup_onelibrary_kept_row_test cues|enginepage|fields|tempo|engine|strangekey|spelling|badrow|listed|undo|unlisted\n";
        return 2;
    }
    return failures ? 1 : 0;
}
