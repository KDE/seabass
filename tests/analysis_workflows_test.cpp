// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Whole workflows (#245) on MP3s with a non-zero lead-in, in all three
// libraries of tests/fixtures/cue-offsets:
//   sync        Sync Cue Points with Engine winning a conflict changes that
//               one cue and nothing else.
//   plain-sync  A sync without a question onto rekordbox and OneLibrary
//               keeps a pad's lack of colour.

#undef NDEBUG
#include <cassert>

#include <QCoreApplication>
#include <QSignalSpy>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include "domain/engine_cue_translation.hpp"
#include "dressed_cues.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/sync_controller.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
namespace domain = seabass::domain;
namespace infrastructure = seabass::infrastructure;
namespace testing = seabass::testing;
using domain::CuePoint;
using domain::Track;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::pathToQString;
using seabass::gui::SyncController;

namespace
{

// The track the cases edit, lead-in 51 ms.
const char *const SyncFile = "beats-D-lame-44100.mp3";

struct Stick
{
    fs::path root;
    fs::path pioneer() const { return root / "PIONEER"; }
    fs::path engine() const { return root / "Engine Library"; }
    std::string database() const { return pathToUtf8(engine() / "Database2" / "m.db"); }
    QString pioneerPath() const { return pathToQString(pioneer()); }
    QString enginePath() const { return pathToQString(engine()); }
    fs::path audio(const std::string &file) const { return root / "Contents" / "UnknownArtist" / "UnknownAlbum" / file; }
};

void invalidate(const Stick &stick)
{
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
}

Track rowIn(const std::vector<Track> &rows, const std::string &file)
{
    for (const Track &row : rows) {
        if (pathToUtf8(pathFromUtf8(row.filePath).filename()) == file) {
            return row;
        }
    }
    std::cerr << "no row of " << file << "\n";
    assert(false);
    return {};
}

// The track's three rows: DeviceLibrary, OneLibrary, Engine (its cues on
// rekordbox's timeline, or on Engine's own).
std::vector<Track> rowsOf(const Stick &stick, const std::string &file, bool engineOwnTimeline = false)
{
    infrastructure::rekordbox::KaitaiRekordboxReader device(pathToUtf8(stick.pioneer()));
    infrastructure::onelibrary::OneLibraryReader one(pathToUtf8(stick.pioneer()), infrastructure::ReadFor::Writing);
    infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick.engine()));
    engine.setCorrectMp3CueTiming(!engineOwnTimeline);
    return {rowIn(device.readAll(), file), rowIn(one.readAll(), file), rowIn(engine.readAll(), file)};
}

const char *const Libraries[] = {"DeviceLibrary", "OneLibrary", "Engine"};

// Every cue of a row, names, colours, loops and places, one line each.
std::string cuesOf(const Track &row)
{
    std::string out;
    for (const CuePoint &cue : row.cues) {
        out += (cue.kind == CuePoint::Kind::Hot ? "pad " + std::to_string(cue.hotCueNumber) : std::string("memory")) + " at "
            + std::to_string(std::llround(cue.positionMs))
            + (cue.isLoop ? " to " + std::to_string(std::llround(cue.loopEndMs)) : "") + " '" + cue.comment + "' "
            + cue.color + "\n";
    }
    return out;
}

std::string userFieldsOf(const Track &row)
{
    std::string out = row.title + "|" + row.artist + "|" + row.album + "|" + row.comment + "|"
        + (row.rating ? std::to_string(*row.rating) : "-") + "|";
    for (const auto &playlist : row.playlists) {
        out += playlist.name + ",";
    }
    return out;
}

// The same cues, each place within a millisecond and everything said of it
// unchanged, moved by `moveMs`.
void sameCues(const Track &was, const Track &now, double moveMs, const std::string &at)
{
    const bool sameCount = was.cues.size() == now.cues.size();
    bool same = sameCount;
    for (std::size_t i = 0; same && i < was.cues.size(); ++i) {
        const CuePoint &a = was.cues[i];
        const CuePoint &b = now.cues[i];
        same = a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && a.isLoop == b.isLoop && a.comment == b.comment
            && a.color == b.color && std::abs(b.positionMs - a.positionMs - moveMs) < 1.5
            && (!a.isLoop || std::abs(b.loopEndMs - a.loopEndMs - moveMs) < 1.5);
    }
    if (!same) {
        std::cerr << at << ": expected these moved by " << moveMs << " ms\n" << cuesOf(was) << "but found\n" << cuesOf(now);
    }
    assert(same);
}

// What a DJ makes in rekordbox, on rekordbox's beats, in all three libraries.
void dress(const Stick &stick, const std::string &file, const std::vector<testing::DressedCue> &extra = {})
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer()));
    const Track row = rowIn(reader.readAll(), file);
    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), row.sourceId);
    assert(grid.size() > 40);
    const auto beat = [&](std::size_t i) { return static_cast<std::uint32_t>(std::lround(grid[i].timeMs)); };
    std::vector<testing::DressedCue> cues{{1, beat(8), 0, testing::DjName, 507, 0, 22, 0x00FF00},
                                                {2, beat(12), 0, "1.1Bars", 0, 0, 0, 0x000000},
                                                {4, beat(16), beat(20), testing::LoopName, 108, 0, 36, 0x24FF8C},
                                                {0, beat(24), 0, testing::MemoryName, 260, 3, 0, 0},
                                                {0, beat(32), 0, "Outro", 260, 1, 0, 0}};
    cues.insert(cues.end(), extra.begin(), extra.end());
    const auto anlz = [&](const char *extension) {
        return pathToUtf8(stick.root / pathFromUtf8(row.analysisFile.substr(1, row.analysisFile.size() - 4) + extension));
    };
    testing::dressAnalysisFiles(anlz("EXT"), anlz("DAT"), cues);
    invalidate(stick);

    const std::vector<CuePoint> made = rowIn(reader.readAll(), file).cues;
    assert(made.size() == cues.size());
    infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
    const auto ids = one.contentIdsForFile(pathToUtf8(stick.audio(file)));
    assert(!ids.empty());
    one.writeCuesForContents(ids, made);
    infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick.engine()));
    infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
        .writeHotCues(rowIn(engine.readAll(), file).sourceId, made);
    invalidate(stick);
}

Stick freshStick(const fs::path &fixture, const std::string &name, const std::vector<std::string> &dressed,
                const std::vector<testing::DressedCue> &extra = {})
{
    const Stick stick{testing::scratchRoot() / name};
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(fixture / "stick", stick.root, fs::copy_options::recursive);
    for (const std::string &file : dressed) {
        dress(stick, file, extra);
    }
    return stick;
}

template<typename Sender, typename Signal, typename Done>
void waitFor(Sender *sender, Signal signal, Done done)
{
    QSignalSpy spy(sender, signal);
    for (int i = 0; i < 1200 && !done(); ++i) {
        spy.wait(100);
    }
    assert(done());
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    assert(session);
    return session;
}

void save(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); });
    const std::string error = session->lastSummary().value("error").toString().toStdString();
    if (!error.empty()) {
        std::cerr << "save: " << error << "\n";
    }
    assert(error.empty());
}

// Analyse again of every dressed track, staged, its cues to move with the grid.
std::string bytesOf(const fs::path &file)
{
    return testing::fileBytes(file);
}

std::map<std::string, std::string> filesUnder(const fs::path &root, const std::vector<std::string> &folders)
{
    std::map<std::string, std::string> files;
    for (const std::string &folder : folders) {
        for (const auto &entry : fs::recursive_directory_iterator(root / folder)) {
            if (entry.is_regular_file()) {
                files[pathToUtf8(fs::relative(entry.path(), root))] = bytesOf(entry.path());
            }
        }
    }
    return files;
}

std::map<std::string, std::vector<std::string>> oneLibraryBesidesCues(const Stick &stick)
{
    namespace ol = infrastructure::onelibrary;
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer()));
    ol::SqlCipherLibrary library;
    ol::SqlCipherDb connection(library, db, /*readOnly=*/true);
    connection.exec(ol::oneLibraryKeyPragma(db));
    const auto column = [&](const std::string &sql) {
        std::vector<std::string> values;
        ol::SqlCipherStatement select(connection, sql);
        while (select.step()) {
            values.push_back(select.columnText(0));
        }
        return values;
    };
    std::map<std::string, std::vector<std::string>> tables;
    for (const std::string &table : column("SELECT name FROM sqlite_master WHERE type = 'table' AND name <> 'cue'")) {
        std::string row;
        for (const std::string &name : column("SELECT name FROM pragma_table_info('" + table + "')")) {
            row += (row.empty() ? "" : "||'|'||") + std::string("quote(\"") + name + "\")";
        }
        tables[table] = column("SELECT " + row + " FROM \"" + table + "\" ORDER BY 1");
    }
    assert(!tables.at("content").empty());
    return tables;
}

// An analysis file's sections, the two kinds of cue list left out.
std::vector<std::string> sectionsBesidesCues(const std::string &bytes)
{
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value = (value << 8) | static_cast<unsigned char>(bytes.at(at + i));
        }
        return value;
    };
    std::vector<std::string> sections;
    for (std::size_t at = word(4); at + 12 <= bytes.size(); at += word(at + 8)) {
        assert(word(at + 8) >= 12);
        const std::string tag = bytes.substr(at, 4);
        if (tag != "PCOB" && tag != "PCO2") {
            sections.push_back(bytes.substr(at, word(at + 8)));
        }
    }
    assert(!sections.empty());
    return sections;
}

void syncCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_sync", {SyncFile});
    const std::string file = SyncFile;
    // The DJ moves pad 1 a beat on in Engine.
    double engineAt = 0.0;
    {
        const Track row = rowsOf(stick, file)[2];
        std::vector<CuePoint> cues = row.cues;
        for (CuePoint &cue : cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                cue.positionMs += 500.0;
                engineAt = cue.positionMs;
            }
        }
        assert(engineAt > 0.0);
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(row.sourceId, cues);
        invalidate(stick);
    }
    const std::vector<Track> before = rowsOf(stick, file);
    const testing::DatabaseDump engine = testing::dumpDatabase(stick.database());
    const auto one = oneLibraryBesidesCues(stick);
    const std::map<std::string, std::string> files = filesUnder(stick.root, {"PIONEER", "Contents"});

    SyncController controller;
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitFor(&controller, &SyncController::busyChanged, [&] { return !controller.busy(); });
    assert(controller.errorMessage().isEmpty());
    int index = -1;
    bool engineIsA = false;
    const auto &conflicts = controller.plansModel()->conflicts();
    for (std::size_t i = 0; i < conflicts.size(); ++i) {
        if (pathToUtf8(pathFromUtf8(conflicts[i].sourceA.filePath).filename()) == file) {
            index = static_cast<int>(i);
            engineIsA = conflicts[i].sourceA.format == "engine";
            assert(engineIsA || conflicts[i].sourceB.format == "engine");
        }
    }
    assert(index >= 0 && "pad 1 in two places is a conflict");
    controller.resolveConflict(index, engineIsA);
    assert(controller.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);

    const std::vector<Track> after = rowsOf(stick, file);
    for (std::size_t i = 0; i < after.size(); ++i) {
        Track expected = before[i];
        for (CuePoint &cue : expected.cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                cue.positionMs = engineAt;
            }
        }
        sameCues(expected, after[i], 0.0, file + " synced, " + Libraries[i]);
        assert(userFieldsOf(after[i]) == userFieldsOf(before[i]));
    }
    // Engine won, so no row of its database changes but Information, where the
    // save records the rekordbox library as imported.
    auto engineNow = testing::dumpDatabase(stick.database());
    engineNow["Information"] = engine.at("Information");
    const auto engineDifferences = testing::differences(engine, engineNow);
    testing::printDifferences(engineDifferences);
    assert(engineDifferences.empty());
    const auto oneNow = oneLibraryBesidesCues(stick);
    for (const auto &[table, rows] : one) {
        if (oneNow.at(table) != rows) {
            std::cerr << "OneLibrary table " << table << " changed\n";
        }
    }
    assert(oneNow == one);
    const std::string dat = before[0].analysisFile.substr(1, before[0].analysisFile.size() - 4);
    int cueFiles = 0;
    for (const auto &[name, bytes] : filesUnder(stick.root, {"PIONEER", "Contents"})) {
        if (name.find("exportLibrary.db") != std::string::npos) {
            continue;
        }
        const auto was = files.find(name);
        if (was == files.end()) {
            std::cerr << name << " is new\n";
            assert(false);
        }
        if (was->second == bytes) {
            continue;
        }
        if (name != dat + "DAT" && name != dat + "EXT") {
            std::cerr << name << " changed\n";
            assert(false);
        }
        ++cueFiles;
        assert(sectionsBesidesCues(was->second) == sectionsBesidesCues(bytes));
    }
    assert(cueFiles == 2);
    std::cout << "sync OK\n";
}

// A sync without a question onto rekordbox and OneLibrary. Engine already
// holds the memory cues' pads, plus two cues for them: a new one on pad 7,
// and one on pad 8, where rekordbox's export left a colourless cue at 0:00.
void plainSyncCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_plain", {SyncFile}, {{8, 0, 0, "", 0, 0, 0, 0x000000}});
    const std::string file = SyncFile;
    double pad7At = 0.0;
    double pad8At = 0.0;
    {
        const std::vector<Track> rows = rowsOf(stick, file);
        std::vector<CuePoint> own = rows[0].cues;
        std::erase_if(own, [](const CuePoint &cue) { return cue.positionMs < 1.0; });
        std::vector<CuePoint> cues = domain::translateCuesForEngine(own, {}).cues;
        const auto first = std::find_if(cues.begin(), cues.end(), [](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1;
        });
        assert(first != cues.end());
        pad7At = first->positionMs + 1000.0;
        pad8At = first->positionMs + 2000.0;
        cues.push_back(CuePoint{CuePoint::Kind::Hot, 7, pad7At, "", ""});
        cues.push_back(CuePoint{CuePoint::Kind::Hot, 8, pad8At, "", ""});
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(rows[2].sourceId, cues);
        invalidate(stick);
    }
    const std::vector<Track> before = rowsOf(stick, file);

    SyncController controller;
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitFor(&controller, &SyncController::busyChanged, [&] { return !controller.busy(); });
    assert(controller.errorMessage().isEmpty());
    int index = -1;
    const auto &plans = controller.plansModel()->plans();
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const domain::SyncPlan &plan = plans[i];
        if (pathToUtf8(pathFromUtf8(plan.match.trackA.filePath).filename()) == file && !plan.needsChoice
            && plan.direction != domain::SyncPlan::Direction::None) {
            index = static_cast<int>(i);
        }
    }
    assert(index >= 0 && "a pad only Engine holds is written without a question");
    controller.plansModel()->setAllIncluded(false);
    controller.plansModel()->setIncluded(index, true);
    controller.stageSelected();
    assert(controller.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);

    const std::vector<Track> after = rowsOf(stick, file);
    const auto padOf = [](const Track &row, int pad) {
        for (const CuePoint &cue : row.cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
                return cue;
            }
        }
        std::cerr << "no pad " << pad << " among\n" << cuesOf(row);
        assert(false);
        return CuePoint{};
    };
    const auto rest = [](Track row) {
        std::erase_if(row.cues, [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 7; });
        return row;
    };
    for (std::size_t i = 0; i < after.size(); ++i) {
        const std::string at = file + " synced without a question, " + Libraries[i];
        sameCues(rest(before[i]), rest(after[i]), 0.0, at);
        assert(userFieldsOf(after[i]) == userFieldsOf(before[i]));
        const CuePoint pad7 = padOf(after[i], 7);
        const CuePoint pad8 = padOf(after[i], 8);
        assert(std::abs(pad7.positionMs - pad7At) < 1.5 && std::abs(pad8.positionMs - pad8At) < 1.5);
        // A pad that is new takes the colour Engine gave it, pad 7's purple.
        assert(pad7.color == "#00A8A9");
        // Pad 8 had a cue without a colour, and Engine's red is nobody's choice.
        const bool engine = i == 2;
        if (engine ? pad8.color != "#1571E2" : !(pad8.color.empty() || pad8.color == "#000000")) {
            std::cerr << at << ": pad 8 is '" << pad8.color << "'\n" << cuesOf(after[i]);
            assert(false);
        }
    }
    std::cout << "plain sync OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    if (argc != 3) {
        std::cerr << "usage: analysis_workflows_test <tests/fixtures/cue-offsets> sync|plain-sync\n";
        return 2;
    }
    const std::string scope = argv[2];
    testing::sandboxSeabassHome(testing::scratchRoot() / ("analysis_workflows_home_" + scope));
    testing::sandboxSettings(testing::scratchRoot() / ("analysis_workflows_config_" + scope));
    QCoreApplication app(argc, argv);
    const fs::path fixture = pathFromUtf8(argv[1]);
    if (scope == "sync") {
        syncCase(fixture);
    } else if (scope == "plain-sync") {
        plainSyncCase(fixture);
    } else {
        std::cerr << "unknown case " << scope << "\n";
        return 2;
    }
    return 0;
}
