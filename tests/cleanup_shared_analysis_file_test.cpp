// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #466: Clean Up keeps a copy whose export.pdb and OneLibrary rows name one
// analysis file. Each library's write replaces that file's cues whole, so
// both must write the same union of what the removed copies carry, or the one
// written last drops what the other brought.
//
// On a copy of the fixture stick, K kept, A removed with x in its export.pdb
// file and z in the OneLibrary row's own file, B removed, in rekordbox only,
// with y:
//
//   three  x, y and z all in the shared file and in OneLibrary's cue table
//   two    the same without B
//   only   B alone: y in both, though OneLibrary lists no removed copy
//   apart  K's rows name different files: each library keeps its own list
//   pad    x and z on one pad: export.pdb's x in both libraries
//   none   domain: rows that name no file keep each library's own list
//   rows   #626: no row of the stick counts as another song's

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/change_helpers.hpp"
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

// Last: its macros have the names of sqlcipher_dyn.hpp's constants.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;
namespace ol = seabass::infrastructure::onelibrary;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAIL: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

[[noreturn]] void stop(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

struct Stick
{
    fs::path root;
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    std::string libraryDb() const { return ol::OneLibraryCueWriter::dbPathFor(pioneer()); }
};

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

void forget(const Stick &stick)
{
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
}

std::vector<Track> cleanupScan(const Stick &stick)
{
    forget(stick);
    application::CancellationToken token;
    auto read = readAllStickCatalogs(stick.pioneer(), application::NullProgressReporter::instance(), token);
    auto scan = application::collapseForCleanupScan(read.catalogs, read.failed, {});
    if (!scan.collapsedAcrossCatalogs) {
        stop("the scan did not read every library");
    }
    return std::move(scan.rows);
}

const Track &copyAt(const std::vector<Track> &rows, const std::string &path)
{
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const Track &t) { return t.filePath == path; });
    if (it == rows.end()) {
        stop("the scan lost " + path);
    }
    return *it;
}

std::vector<Track> rekordboxRows(const Stick &stick)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    auto rows = reader.readTracks();
    reader.fillCues(rows);
    return rows;
}

// SQL on the scratch stick's own copy of the library, never the fixture's.
void exec(const Stick &stick, const std::string &sql)
{
    const ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/false);
    db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
    db.exec(sql);
}

std::vector<CuePoint> tableCues(const Stick &stick, const std::string &contentId)
{
    const ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/true);
    db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
    ol::SqlCipherStatement rows(db, "SELECT kind, inUsec FROM cue WHERE content_id = " + contentId);
    std::vector<CuePoint> cues;
    while (rows.step()) {
        if (rows.columnInt64(0) > 0) {
            cues.push_back(hot(static_cast<int>(rows.columnInt64(0)), static_cast<double>(rows.columnInt64(1)) / 1000.0));
        }
    }
    return cues;
}

// A copy of a row's analysis files at a path of their own, which the
// OneLibrary row `contentId` is pointed at. The copy's path is given back.
std::string ownAnalysisFile(const Stick &stick, const std::string &analysisFile, const std::string &folder,
                            const std::string &contentId)
{
    const fs::path from = stick.root / pathFromUtf8(analysisFile.substr(1)).parent_path();
    const std::string to = "/PIONEER/USBANLZ/P466/" + folder;
    fs::create_directories(stick.root / pathFromUtf8(to.substr(1)));
    for (const auto &entry : fs::directory_iterator(from)) {
        fs::copy_file(entry.path(), stick.root / pathFromUtf8(to.substr(1)) / entry.path().filename());
    }
    const std::string own = to + "/ANLZ0000.DAT";
    exec(stick, "UPDATE content SET analysisDataFilePath = '" + own + "' WHERE content_id = " + contentId);
    return own;
}

void addCue(const Stick &stick, const std::string &analysisFile, std::vector<CuePoint> cues, const CuePoint &extra)
{
    cues.push_back(extra);
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(analysisFile, cues);
}

void takeOutOfOneLibrary(const Stick &stick, const std::string &contentId)
{
    std::vector<std::string> naming;
    {
        const ol::SqlCipherLibrary lib;
        ol::SqlCipherDb db(lib, stick.libraryDb(), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
        ol::SqlCipherStatement tables(db, "SELECT m.name FROM sqlite_master m, pragma_table_info(m.name) c WHERE "
                                          "m.type = 'table' AND m.name != 'content' AND c.name = 'content_id'");
        while (tables.step()) {
            naming.push_back(tables.columnText(0));
        }
    }
    for (const std::string &table : naming) {
        exec(stick, "DELETE FROM " + table + " WHERE content_id = " + contentId);
    }
    exec(stick, "DELETE FROM content WHERE content_id = " + contentId);
}

struct Pick
{
    Track row;  // export.pdb's own row, with its cues
    std::string plusId;
};

// The first three files that export.pdb and OneLibrary both list on one
// analysis file, none of the pads 6 to 8 taken.
std::vector<Pick> pickThree(const Stick &stick)
{
    const auto rows = cleanupScan(stick);
    std::vector<Pick> picked;
    std::set<std::string> files;
    for (const Track &row : rekordboxRows(stick)) {
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const Track &t) {
            return t.filePath == row.filePath && domain::rowIdIn(t, "rekordbox") == row.sourceId;
        });
        if (it == rows.end() || row.analysisFile.empty() || domain::rowIdIn(*it, "onelibrary").empty()
            || domain::rowIdsIn(*it, "rekordbox").size() != 1 || domain::rowIdsIn(*it, "onelibrary").size() != 1
            || row.durationSeconds < 60.0 || files.count(row.analysisFile)
            || !fs::exists(stick.root / pathFromUtf8(row.analysisFile.substr(1)))
            || std::any_of(row.cues.begin(), row.cues.end(), [](const CuePoint &c) {
                   return c.kind == CuePoint::Kind::Hot && c.hotCueNumber >= 6;
               })) {
            continue;
        }
        files.insert(row.analysisFile);
        picked.push_back({row, domain::rowIdIn(*it, "onelibrary")});
        if (picked.size() == 3) {
            return picked;
        }
    }
    stop("the fixture has no three files to use");
}

struct Case
{
    std::string name;
    bool withA, withB, keptApart;
    int padOfZ;
    // In export.pdb's analysis file, then in OneLibrary's cue table.
    bool x[2], y[2], z[2];
};

void run(const fs::path &fixture, const fs::path &scratch, const Case &c)
{
    const Stick stick{scratch / c.name};
    fs::create_directories(stick.root);
    fs::copy(fixture / "rekordbox", stick.root / "PIONEER", fs::copy_options::recursive);
    const auto picked = pickThree(stick);
    const Pick &k = picked[0], &a = picked[1], &b = picked[2];
    const CuePoint x = hot(8, 9000.0), y = hot(7, 12000.0), z = hot(c.padOfZ, 15000.0);

    if (c.withA) {
        const std::string own = ownAnalysisFile(stick, a.row.analysisFile, "0000000A", a.plusId);
        addCue(stick, a.row.analysisFile, a.row.cues, x);
        addCue(stick, own, a.row.cues, z);
    }
    if (c.keptApart) {
        ownAnalysisFile(stick, k.row.analysisFile, "0000000C", k.plusId);
    }
    if (c.withB) {
        addCue(stick, b.row.analysisFile, b.row.cues, y);
        takeOutOfOneLibrary(stick, b.plusId);
    }

    const auto rows = cleanupScan(stick);
    domain::DuplicateCleanupPlan plan;
    plan.survivor = copyAt(rows, k.row.filePath);
    if (c.withA) {
        plan.toRemove.push_back(copyAt(rows, a.row.filePath));
    }
    if (c.withB) {
        plan.toRemove.push_back(copyAt(rows, b.row.filePath));
        if (!domain::rowIdIn(plan.toRemove.back(), "onelibrary").empty()) {
            stop(c.name + ": B is still in OneLibrary");
        }
    }
    plan.group.tracks = {plan.survivor};
    plan.group.tracks.insert(plan.group.tracks.end(), plan.toRemove.begin(), plan.toRemove.end());
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");

    forget(stick);
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(stick.root / "PIONEER"), {});
    const SaveLoopResult result = runSaveLoop(
        {std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), pathToQString(stick.root / "PIONEER"), plan, 1)},
        ctx);
    check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty(),
          c.name + ": the group is cleaned " + result.error.toStdString());

    const auto after = rekordboxRows(stick);
    const std::vector<CuePoint> held[2] = {copyAt(after, k.row.filePath).cues, tableCues(stick, k.plusId)};
    const char *const where[2] = {"export.pdb's analysis file", "OneLibrary's cue table"};
    for (int i = 0; i < 2; ++i) {
        const auto expect = [&](const char *name, const CuePoint &cue, bool wanted) {
            check(hasCue(held[i], cue) == wanted, c.name + ": " + name + (wanted ? " is in " : " is not in ") + where[i]);
        };
        expect("x", x, c.x[i]);
        expect("y", y, c.y[i]);
        expect("z", z, c.z[i]);
        // Whoever wrote last, what K had is there.
        check(std::all_of(k.row.cues.begin(), k.row.cues.end(),
                          [&](const CuePoint &cue) { return cue.kind != CuePoint::Kind::Hot || hasCue(held[i], cue); }),
              c.name + ": the kept copy's own hot cues are in " + where[i]);
    }
}

// Every file of the stick, as the page folds it from three libraries: Engine's
// paths are relative and its numbers its own, some files are in one library
// only, and none is there. No row counts as another song's (#626), but for the
// one that is given another file.
void everyRowIsItsOwn(const fs::path &fixture, const fs::path &scratch)
{
    const Stick stick{scratch / "rows"};
    fs::create_directories(stick.root);
    fs::copy(fixture / "rekordbox", stick.root / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick.root / "Engine Library", fs::copy_options::recursive);
    LibraryCatalogCache::instance().invalidate("engine", pathToUtf8(stick.root / "Engine Library"));
    const auto files = cleanupScan(stick);
    const QString pioneer = pathToQString(stick.root / "PIONEER");
    const auto left = [&] {
        LibraryCatalogCache::instance().invalidate("engine", pathToUtf8(stick.root / "Engine Library"));
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pioneer,
                        pathToQString(stick.root / "Engine Library"));
        std::vector<std::string> titles;
        for (const Track &file : files) {
            if (rowIsAnotherSong(ctx, file, QStringLiteral("rekordbox"), pioneer)) {
                titles.push_back(file.filePath);
            }
        }
        return titles;
    };
    int inOne = 0;
    const Track *inAll = nullptr;
    for (const Track &file : files) {
        inOne += file.catalogRows.size() == 1 ? 1 : 0;
        if (file.catalogRows.size() > 2 && !domain::rowIdIn(file, "engine").empty()
            && domain::rowIdIn(file, "engine") != domain::rowIdIn(file, "rekordbox")) {
            inAll = &file;
        }
    }
    check(inOne > 0 && inAll, "rows: a file in one library only, and one in all three under other numbers");
    const auto none = left();
    check(none.empty(), "rows: none is another song's" + (none.empty() ? std::string() : ", but " + none.front()));
    if (!inAll) {
        return;
    }
    sqlite3 *raw = nullptr;
    const std::string sql = "UPDATE Track SET path = '../Contents/another-song.mp3' WHERE id = " + domain::rowIdIn(*inAll, "engine");
    const bool given = sqlite3_open(pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db").c_str(), &raw) == SQLITE_OK
        && sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_changes(raw) == 1;
    sqlite3_close(raw);
    check(given && left() == std::vector<std::string>{inAll->filePath}, "rows: the one given another file in Engine is");
}

void noneCase()
{
    domain::DuplicateCleanupPlan plan;
    plan.survivor.catalogRows = {{"rekordbox", "1", {}}, {"onelibrary", "1", {}}};
    Track removed;
    removed.catalogRows = {{"rekordbox", "2", {hot(3, 9000.0)}}, {"onelibrary", "2", {hot(4, 15000.0)}}};
    plan.toRemove = {removed};
    check(domain::mergedCuesFor(plan, "rekordbox").size() == 1 && domain::mergedCuesFor(plan, "onelibrary").size() == 1,
          "none: rows that name no file keep each library's own list");
    check(domain::cuesPreservedBy(plan) == 2, "none: two cues are kept");
    plan.survivor.catalogRows[0].analysisFile = "/PIONEER/USBANLZ/P001/0000000A/ANLZ0000.DAT";
    plan.survivor.catalogRows[1].analysisFile = "/PIONEER/USBANLZ/p001/0000000a/ANLZ0000.DAT";
    check(domain::mergedCuesFor(plan, "rekordbox").size() == 2 && domain::mergedCuesFor(plan, "onelibrary").size() == 2,
          "none: named in another case, the file is one and both get one list");
    check(domain::cuesPreservedBy(plan) == 2, "none: still two cues are kept, not four");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        stop("usage: cleanup_shared_analysis_file_test <one_stick_two_catalogs>");
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = argv[1];
    fs::create_directories(testing::scratchRoot());
    const fs::path scratch = fs::canonical(testing::scratchRoot()) / "cleanup_shared_analysis_file_test";
    fs::remove_all(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const Case cases[] = {
        {"three", true, true, false, 6, {true, true}, {true, true}, {true, true}},
        {"two", true, false, false, 6, {true, true}, {false, false}, {true, true}},
        {"only", false, true, false, 6, {false, false}, {true, true}, {false, false}},
        {"apart", true, false, true, 6, {true, false}, {false, false}, {false, true}},
        {"pad", true, false, false, 8, {true, true}, {false, false}, {false, false}},
    };
    for (const Case &c : cases) {
        run(fixture, scratch, c);
    }
    noneCase();
    everyRowIsItsOwn(fixture, scratch);

    fs::remove_all(scratch);
    std::cout << failures << " failures" << std::endl;
    return failures == 0 ? 0 : 1;
}
