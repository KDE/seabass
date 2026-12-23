// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #422 through a save: Add Cue plans on the catalog cache's rows and
// writes the track's whole cue set. A player stored a pad on the track
// and was pulled without ejecting, so that commit is in m.db's -wal
// alone and the database file is as it was when Seabass read the stick
// before. The save must start from the player's cues, not from the rows
// the cache held: the pad the player stored is still there afterwards,
// next to the one the save added.
//
// Usage: catalog_cache_wal_save_test FIXTURE_DIR (tests/fixtures/mp3-lead-in)

#include <QString>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "wal_left_behind.hpp"

// After the rest: sqlcipher_dyn.hpp has constants its macros would replace.
#include <sqlite3.h>

using namespace seabass::gui;
using seabass::domain::CuePoint;
using seabass::domain::Track;
namespace fs = std::filesystem;

int main(int argc, char **argv)
{
    if (argc < 2 || !fs::is_directory(argv[1])) {
        std::cerr << "usage: catalog_cache_wal_save_test FIXTURE_DIR (tests/fixtures/mp3-lead-in)\n";
        return 2;
    }
    const fs::path fixtures = seabass::pathFromUtf8(argv[1]);
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_catalog_cache_wal_save_test";
    fs::remove_all(stick);
    const fs::path library = stick / "Engine Library";
    fs::create_directories(library);
    const fs::path file = library / "song.mp3";
    fs::copy_file(fixtures / "lame-cbr-44100.mp3", file);

    Track t;
    t.sourceId = "r0";
    t.title = "Pad Test";
    t.artist = "Artist";
    t.filePath = seabass::pathToUtf8(file);
    t.bpm = 120.0;
    t.durationSeconds = 300.0;
    t.cues = {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "intro"}};
    const auto created = seabass::infrastructure::engine::EngineLibraryCreator::create(
        seabass::pathToUtf8(library), {t}, seabass::infrastructure::engine::EngineSchemaGeneration::V2, {});
    assert(created.errorMessage.empty() && created.tracksCreated == 1);
    const fs::path mdb = library / "Database2" / "m.db";
    {
        sqlite3 *db = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(mdb).c_str(), &db) == SQLITE_OK);
        assert(sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    const std::string sourceId = [&] {
        auto db = djinterop::engine::load_database(seabass::pathToUtf8(library));
        return std::to_string(db.tracks().front().id());
    }();

    // Seabass read the stick before: the cache holds the track with pad 1.
    const std::string root = seabass::pathToUtf8(library);
    const auto held = LibraryCatalogCache::instance().tracksFor("engine", root);
    assert(held.size() == 1 && held.front().cues.size() == 1);

    // The player stores pad 3 and is pulled: the commit is in the -wal.
    seabass::testing::WalLeftBehind left(mdb);
    {
        sqlite3 *holder = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(mdb).c_str(), &holder) == SQLITE_OK);
        assert(sqlite3_exec(holder, "SELECT count(*) FROM Track;", nullptr, nullptr, nullptr) == SQLITE_OK);
        {
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter player(root);
            std::vector<CuePoint> cues = held.front().cues;
            cues.push_back(CuePoint{CuePoint::Kind::Hot, 3, 9000.0, "#0000ff", "break"});
            player.writeHotCues(sourceId, cues);
        }
        left.takeLog();
        sqlite3_close(holder);
    }
    left.leaveAsPulled();

    auto &noProgress = seabass::application::NullProgressReporter::instance();
    seabass::application::CancellationToken token;
    const QString qroot = pathToQString(library);
    const SaveLoopResult result = [&] {
        SaveContext ctx(token, noProgress, {}, {}, qroot);
        std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<AddCueChange>(
            QStringLiteral("engine"), qroot, QString::fromStdString(sourceId), 7000.0, QStringLiteral("hot"), 2,
            QStringLiteral("#00FF00"), QString(), false, 0.0, QStringLiteral("Pad Test"))};
        return runSaveLoop(changes, ctx);
    }();
    if (!result.error.isEmpty()) {
        std::cerr << "save failed: " << result.error.toStdString() << "\n";
    }

    const auto pads = [&] {
        auto db = djinterop::engine::load_database(root);
        std::vector<bool> set;
        for (const auto &cue : db.tracks().front().hot_cues()) {
            set.push_back(cue.has_value());
        }
        return set;
    }();
    std::cout << "after the save: error \"" << result.error.toStdString() << "\", applied " << result.appliedIds.size()
              << ", pads set:";
    for (std::size_t i = 0; i < pads.size(); ++i) {
        if (pads[i]) {
            std::cout << " " << i + 1;
        }
    }
    std::cout << "\n";
    const bool kept = pads.size() >= 3 && pads[0] && pads[1] && pads[2];
    if (!kept) {
        std::cerr << "FAIL: the pad a player left in m.db's -wal is gone after the save\n";
    }
    assert(kept && "the save starts from the player's cues, not the rows the cache held");
    fs::remove_all(stick);
    std::cout << "catalog_cache_wal_save_test OK\n";
    return 0;
}
