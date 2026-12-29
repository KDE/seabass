// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// DetectedStickListModel's engineUpdate and syncNeeded roles, the stick
// card badge of Sync after Rekordbox Export, through the real
// MediaController on a copy of the anonymized fixture opened as a folder
// (openFolder runs detect(), which starts the stick's request), never on
// the fixture itself and never on a stick.
//
// What it pins: the roles come from one request per stick and data()
// reads nothing (the catalog cache's passes are counted around a sweep of
// every role of every row); a current baseline is answered without a
// catalog read; and the answer follows the stick after refreshSyncNeeded()
// (a recorded baseline, a moved pdb sequence, a levelled counter), and
// after export.pdb changes outside Seabass while the stick stays listed,
// through the stat timer alone.
//
// The fixture copy ships in "Sync Needed" state (pdb 15132, Engine
// counter 14204) with no baseline, and rekordbox playlist paths Engine
// lacks (seabass-cli sync-after-export proposes 1 create and 925 adds on
// it), so it starts at "library".

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/summarize_engine_update.hpp"
#include "domain/engine_update_planning.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "fixture_copy.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "hang_limit.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

namespace fs = std::filesystem;
using seabass::gui::DetectedStickListModel;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::MediaController;
using seabass::gui::pathToQString;
using seabass::pathFromUtf8;
using seabass::pathToGenericUtf8;
using seabass::pathToUtf8;

namespace
{

std::atomic<int> g_passes{0};
// Case 7: the next rekordbox pass waits here until released (or cancelled),
// so a stamp tick can come while the request's read is in flight.
std::atomic<bool> g_holdNextRekordbox{false};
std::atomic<bool> g_held{false};
std::atomic<bool> g_release{false};

int rowOf(const DetectedStickListModel &model, const std::string &mountPoint)
{
    const auto &sticks = model.sticks();
    for (size_t i = 0; i < sticks.size(); ++i) {
        if (sticks[i].mountPoint == mountPoint) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Every role of every row, the way a view and get() ask: the passes the
// cache ran before and after must be the same.
void readEveryRole(DetectedStickListModel &model)
{
    const auto roles = model.roleNames();
    for (int row = 0; row < model.rowCount(); ++row) {
        for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) {
            (void)model.data(model.index(row), it.key());
        }
        (void)model.get(row);
    }
}

// Waits for the next answer of the stick's request: a dataChanged on its
// row naming the engineUpdate role.
void waitForAnswer(DetectedStickListModel &model, const std::string &mountPoint, int &answers, int expected)
{
    QElapsedTimer timer;
    timer.start();
    while (answers < expected && timer.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    assert(answers == expected && "the request answered");
    (void)model;
    (void)mountPoint;
}

QString roleText(DetectedStickListModel &model, int row, int role)
{
    return model.data(model.index(row), role).toString();
}

void writePdbSequence(const fs::path &pioneer, std::uint32_t sequence)
{
    std::fstream pdb(pioneer / "rekordbox" / "export.pdb", std::ios::binary | std::ios::in | std::ios::out);
    assert(pdb);
    pdb.seekp(5 * sizeof(std::uint32_t));
    const unsigned char bytes[4] = {static_cast<unsigned char>(sequence), static_cast<unsigned char>(sequence >> 8),
                                    static_cast<unsigned char>(sequence >> 16), static_cast<unsigned char>(sequence >> 24)};
    pdb.write(reinterpret_cast<const char *>(bytes), 4);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_update_role_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    QCoreApplication app(argc, argv);
    const fs::path fixture = pathFromUtf8(argv[1]);

    const fs::path scratch = seabass::testing::scratchRoot() / "engine-update-role-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    // openFolder() remembers the folder in the settings store: never the
    // real one (see open_folder_test.cpp for why both belts).
    seabass::testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, pathToQString(scratch / "config"));
    {
        QSettings probe = seabass::gui::openSeabassSettings();
        assert(seabass::testing::settingsFileIsSandboxed(probe.fileName().toStdString(), scratch / "config"));
    }

    // The real passes, counted.
    LibraryCatalogCache counting(
        [real = LibraryCatalogCache::realStageForTesting()](
            LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
            std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
            seabass::application::ProgressReporter &progress, seabass::application::CancellationToken cancel) {
            ++g_passes;
            if (format == "rekordbox" && g_holdNextRekordbox.exchange(false)) {
                g_held = true;
                while (!g_release && !cancel.cancelled()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            real(stage, format, path, tracks, notes, progress, cancel);
        },
        LibraryCatalogCache::realMtimeForTesting());
    LibraryCatalogCache::setInstanceForTesting(&counting);

    const fs::path root = scratch / "stick";
    const fs::path pioneer = root / "PIONEER";
    const fs::path engine = root / "Engine Library";
    std::error_code ec;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
    assert(!ec);
    fs::copy(fixture / "engine", engine, fs::copy_options::recursive, ec);
    assert(!ec);
    const std::string mountPoint = pathToUtf8(root);

    {
        MediaController controller;
        DetectedStickListModel &model = *controller.sticksModel();
        int answers = 0;
        QObject::connect(&model, &DetectedStickListModel::dataChanged,
                         [&](const QModelIndex &from, const QModelIndex &, const QList<int> &roles) {
                             const int row = rowOf(model, mountPoint);
                             if (row >= 0 && from.row() == row && roles.contains(DetectedStickListModel::EngineUpdateRole)) {
                                 ++answers;
                             }
                         });
        const auto roles = model.roleNames();
        assert(roles.value(DetectedStickListModel::EngineUpdateRole) == "engineUpdate");
        assert(roles.value(DetectedStickListModel::SyncNeededRole) == "syncNeeded");

        assert(controller.openFolder(pathToQString(root)).isEmpty());
        const int row = rowOf(model, mountPoint);
        assert(row >= 0);
        // Asked before the answer: nothing known yet, and nothing read.
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole).isEmpty());

        waitForAnswer(model, mountPoint, answers, 1);
        const int afterInsert = g_passes.load();
        assert(afterInsert == 2 && "the Tracks stage of rekordbox and Engine, once each");
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole) == QStringLiteral("library"));
        assert(model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool()
               && "15132 against 14204: the player would offer the import");

        // data() reads nothing: with both catalogs dropped from the cache,
        // so a read in data() would have to run a pass, a hundred sweeps of
        // every role run none.
        counting.invalidate("rekordbox", model.data(model.index(row), DetectedStickListModel::RekordboxPathRole)
                                             .toString()
                                             .toStdString());
        counting.invalidate("engine", model.data(model.index(row), DetectedStickListModel::EnginePathRole)
                                          .toString()
                                          .toStdString());
        for (int i = 0; i < 100; ++i) {
            readEveryRole(model);
        }
        assert(g_passes.load() == afterInsert && "no catalog read in data()");
        std::cout << "case 1 (the request answers \"library\" and data() reads nothing) OK\n";

        // A baseline recorded from rekordbox as it is now, at its sequence:
        // current, so the answer is "" without a catalog read, and the
        // counter test still says what it said.
        {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(pioneer));
            const auto tracks = reader.readAll();
            const auto tree = seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(pioneer));
            // The reader fills each node's parentId, own name and sortOrder
            // from export.pdb (#326: Create Engine Library builds its tree
            // from these): a nested node names a folder that is in the tree,
            // its path is that folder's path plus its own name, and the
            // sort orders are read, not all left at 0.
            {
                std::map<std::uint32_t, const seabass::domain::PlaylistInfo *> byId;
                for (const auto &node : tree) {
                    byId[node.id] = &node;
                }
                int nested = 0;
                bool sortOrderRead = false;
                for (const auto &node : tree) {
                    sortOrderRead = sortOrderRead || node.sortOrder != 0;
                    if (node.parentId == 0) {
                        assert(node.path == node.name);
                        continue;
                    }
                    ++nested;
                    const auto parent = byId.find(node.parentId);
                    assert(parent != byId.end() && parent->second->folder);
                    assert(!node.name.empty() && node.path == parent->second->path + "/" + node.name);
                }
                // This fixture's tree is flat (24 playlists, no folder), so
                // the nested check above has nothing to look at here; pin the
                // values read for two known rows instead.
                assert(tree.size() == 24 && nested == 0 && sortOrderRead);
                const auto first = byId.find(5);
                assert(first != byId.end() && first->second->name == "Playlist 001"
                       && first->second->parentId == 0 && first->second->sortOrder == 1);
                const auto last = byId.find(1);
                assert(last != byId.end() && last->second->name == "Playlist 009"
                       && last->second->sortOrder == 23);
                (void)nested;
                (void)sortOrderRead;
                (void)first;
                (void)last;
            }
            const std::string rootText = pathToUtf8(root);
            auto baseline = seabass::domain::baselineFrom(
                tracks, tree, 15132,
                [&](const std::string &p) { return seabass::application::stickRelativePathOf(p, rootText); },
                [](const std::string &p) { return seabass::application::normalizedPathKey(p); });
            // The fixture's three playlist paths rekordbox spells twice are
            // conflicts on the page; recorded as answered, as a save of the
            // page leaves them, so the library is level from here on. Its
            // one question about the genres nothing recorded stays open
            // (#368): left open it is nothing to sync, and no badge.
            {
                auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(pioneer),
                                                                                       pathToUtf8(engine));
                facts.baseline = baseline;
                const auto plan = seabass::domain::EngineUpdatePlanner::plan(seabass::application::buildEngineUpdateInput(
                    tracks, seabass::infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks(),
                    std::move(facts)));
                int answered = 0;
                for (const auto &conflict : plan.conflicts) {
                    if (conflict.header.key.rfind("cue:", 0) != 0
                        && conflict.header.key != seabass::domain::UnrecordedGenresItemKey) {
                        baseline.declined[conflict.header.key] = conflict.header.rekordboxState;
                        ++answered;
                    }
                }
                assert(answered == 3);
                (void)answered;
            }
            std::string error;
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                root, baseline, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 2);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole).isEmpty());
        assert(model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool());
        assert(g_passes.load() == afterInsert && "a current baseline is answered without reading a catalog");
        std::cout << "case 2 (a current baseline: \"\" with no catalog read) OK\n";

        // The sequence moved, the library did not: only Seabass's record is
        // behind, nothing for the user (#451). The catalogs are read to say
        // so, and only on the next refresh.
        writePdbSequence(pioneer, 15133);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole).isEmpty()
               && "the model holds the last answer until it is asked again");
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 3);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole) == QString());
        // Both Tracks stages: the page's plan, which the badge runs, compares
        // rekordbox with Engine too, and case 1 dropped both from the cache.
        assert(g_passes.load() == afterInsert + 2 && "rekordbox's and Engine's Tracks stage, once each");
        std::cout << "case 3 (the pdb sequence moved: \"\" after reading both catalogs) OK\n";

        // The player's counter levelled (what any save with both catalogs
        // does): syncNeeded goes quiet on the next refresh, the
        // baseline-based answer stays.
        {
            std::string error;
            const bool marked = seabass::infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(engine), 15133,
                                                                                               &error);
            assert(marked && error.empty());
            (void)marked;
        }
        assert(model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool()
               && "data() did not look: the old answer until the request says otherwise");
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 4);
        assert(!model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool());
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole) == QString());
        std::cout << "case 4 (syncNeeded follows the counter through the same request) OK\n";

        // A track the record holds and neither library lists: the page has
        // nothing to remove, so the badge does not say "library" (it did,
        // and clicking it opened an empty page). rekordbox exported since
        // the record (15133 against 15132).
        {
            std::string error;
            auto baseline = seabass::infrastructure::local::readRekordboxBaseline(root, &error);
            assert(baseline && error.empty());
            seabass::domain::BaselineTrack gone;
            gone.pathKey = "contents/removed since.mp3";
            gone.stickRelativePath = "Contents/Removed Since.mp3";
            baseline->tracks.push_back(gone);
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                root, *baseline, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 5);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole) == QString());
        std::cout << "case 5 (a track the record holds and neither library lists: not \"library\") OK\n";

        // The stick from the report: the record is behind both libraries.
        // A playlist renamed and a track added since it was saved, in
        // rekordbox and in Engine alike, so the page, which compares all
        // three, finds nothing for the library; the badge compared
        // rekordbox with the record alone and said "library".
        {
            std::string error;
            auto baseline = seabass::infrastructure::local::readRekordboxBaseline(root, &error);
            assert(baseline && error.empty());
            const auto engineRows = seabass::infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine))
                                        .readTracks();
            const std::string rootText = pathToUtf8(root);
            const auto keyOfRow = [&](const seabass::domain::Track &t) {
                return seabass::application::normalizedPathKey(
                    seabass::application::stickRelativePathOf(t.filePath, rootText));
            };
            auto rekordboxRows = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readAll();
            // Both libraries list a track when the planner pairs its rows
            // (the fixture's Engine files are named apart from rekordbox's).
            std::set<std::string> pairedKeys;
            // In no playlist on either side, so its memberships ask nothing.
            for (const auto &[r, e] : seabass::application::engineUpdatePairs(rekordboxRows, engineRows)) {
                if (r->playlists.empty() && e->playlists.empty()) {
                    pairedKeys.insert(keyOfRow(*r));
                }
            }
            std::set<std::string> enginePaths;
            for (const auto &t : engineRows) {
                for (const auto &m : t.playlists) {
                    enginePaths.insert(m.name);
                }
            }
            // A track both libraries list, taken out of the record.
            const auto both = std::find_if(baseline->tracks.begin(), baseline->tracks.end(),
                                           [&](const auto &t) { return pairedKeys.count(t.pathKey) > 0; });
            assert(both != baseline->tracks.end());
            const std::string added = both->pathKey;
            baseline->tracks.erase(both);
            for (auto &list : baseline->playlists) {
                std::erase(list.members, added);
            }
            // A playlist both libraries hold under one path, recorded under
            // its old name.
            const auto renamed = std::find_if(baseline->playlists.begin(), baseline->playlists.end(), [&](const auto &p) {
                return !p.folder && enginePaths.count(p.path) > 0;
            });
            assert(renamed != baseline->playlists.end());
            renamed->path = "Old " + renamed->path;
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                root, *baseline, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;

            // The page's plan, read in full as the page reads it: nothing
            // for the library.
            const auto plan = seabass::domain::EngineUpdatePlanner::plan(seabass::application::buildEngineUpdateInput(
                std::move(rekordboxRows), engineRows,
                seabass::infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(pioneer), pathToUtf8(engine))));
            assert(!seabass::application::engineUpdateTouchesLibrary(plan) && "the page finds nothing to sync");
        }
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 6);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole) == QString()
               && "the badge agrees with the page");
        std::cout << "case 5b (the record behind both libraries: the badge agrees with the page) OK\n";

        // The record brought up to the stick's export (what Remember this
        // export saves when the page finds nothing): the badge clears.
        {
            std::string error;
            auto baseline = seabass::infrastructure::local::readRekordboxBaseline(root, &error);
            assert(baseline && error.empty());
            baseline->pdbSequence = 15133;
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                root, *baseline, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
        controller.refreshSyncNeeded();
        waitForAnswer(model, mountPoint, answers, 7);
        assert(roleText(model, row, DetectedStickListModel::EngineUpdateRole).isEmpty());
        assert(!model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool());
        std::cout << "case 5c (the record brought up to date: no badge) OK\n";


        // export.pdb rewritten outside Seabass while the stick stays
        // listed (rekordbox exported onto it): no save, no replug, no
        // refreshSyncNeeded(). Untouched, the stat timer asks nothing.
        {
            QElapsedTimer quiet;
            quiet.start();
            while (quiet.elapsed() < MediaController::CatalogStampIntervalMs + 1500) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            assert(answers == 7 && "catalogs untouched: the timer restarts nothing");
        }
        assert(!model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool());
        writePdbSequence(pioneer, 15134);
        waitForAnswer(model, mountPoint, answers, 8);
        assert(model.data(model.index(row), DetectedStickListModel::SyncNeededRole).toBool()
               && "15134 against 15133: the timer saw export.pdb change and asked again");
        std::cout << "case 6 (export.pdb changed outside Seabass: syncNeeded flips on the stat timer) OK\n";

        // A read in flight holds the stamp it took when it started, and stores
        // it when it ends. A stamp tick during the read compares against the
        // previous read's stamp: it must not restart the read (which threw the
        // half-done pass away and read the catalog again).
        const auto holdRekordboxPass = [&] {
            g_held = false;
            g_release = false;
            g_holdNextRekordbox = true;
        };
        const auto waitHeld = [&] {
            QElapsedTimer timer;
            timer.start();
            while (!g_held && timer.elapsed() < seabass::tests::HangLimitMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            assert(g_held && "the request's rekordbox pass started");
        };
        const auto tickAndSettle = [&] {
            controller.checkCatalogStampsForTesting();
            QElapsedTimer settle;
            settle.start();
            while (settle.elapsed() < 1000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
        };
        {
            writePdbSequence(pioneer, 15135);
            const int before = g_passes.load();
            holdRekordboxPass();
            controller.refreshSyncNeeded();
            waitHeld();
            tickAndSettle();
            g_release = true;
            waitForAnswer(model, mountPoint, answers, 9);
            tickAndSettle();
            assert(g_passes.load() == before + 1 && "one rekordbox pass: the tick during the read restarted nothing");
            assert(answers == 9 && "one answer");
        }
        std::cout << "case 7 (a stamp tick during the read does not restart it) OK\n";

        // A write that lands during the read is newer than the stamp the read
        // took: the next tick sees it and asks once more, exactly once.
        {
            writePdbSequence(pioneer, 15136);
            const int before = g_passes.load();
            holdRekordboxPass();
            controller.refreshSyncNeeded();
            waitHeld();
            // Same size: only the time tells the two writes apart, and a
            // filesystem without fine timestamps can give both the same one.
            const auto pdbPath = pioneer / "rekordbox" / "export.pdb";
            const auto readTime = fs::last_write_time(pdbPath);
            for (int tries = 0; tries < 200 && fs::last_write_time(pdbPath) == readTime; ++tries) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                writePdbSequence(pioneer, 15137);
            }
            assert(fs::last_write_time(pdbPath) != readTime && "the write during the read has a time of its own");
            g_release = true;
            waitForAnswer(model, mountPoint, answers, 10);
            assert(g_passes.load() == before + 1);
            tickAndSettle();
            waitForAnswer(model, mountPoint, answers, 11);
            tickAndSettle();
            assert(g_passes.load() == before + 2 && "the write during the read: one more rekordbox pass");
            assert(answers == 11 && "and one more answer, no more");
        }
        std::cout << "case 7b (export.pdb written during the read: one more read on the next tick) OK\n";

        // Closing the folder forgets the answer with the row.
        controller.closeFolder(pathToQString(root));
        assert(rowOf(model, mountPoint) < 0);
    }

    // The songs in Engine's playlists do not read (#643): the badge cannot tell
    // and says nothing. Every one of them looked taken out, which is "library".
    {
        const auto badge = [&] {
            return MediaController::readEngineUpdate(pathToUtf8(pioneer), pathToUtf8(engine), {});
        };
        seabass::testing::UnreadEnginePlaylists damage(pathToUtf8(engine / "Database2" / "m.db"));
        const auto unread = badge();
        std::cout << "unread: \"" << unread.engineUpdate.toStdString() << "\", " << unread.error.toStdString() << "\n";
        assert(unread.readCatalogs && "the record is behind, so the libraries are asked");
        assert(unread.engineUpdate.isEmpty());
        assert(unread.error.contains(QStringLiteral("playlists of this stick's Engine Library could not be read"))
               && unread.error.contains(QStringLiteral("cannot tell whether Engine has all of rekordbox's export")));
        damage.putBack();
        const auto whole = badge();
        assert(whole.readCatalogs && whole.error.isEmpty() && "read again: an answer");
        std::cout << "case 8 (Engine's playlists unread: no guess on the badge) OK\n";
    }
    LibraryCatalogCache::setInstanceForTesting(nullptr);
    fs::remove_all(scratch, ec);
    std::cout << "engine_update_role_test OK\n";
    return 0;
}
