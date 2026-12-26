// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Empty libraries on a stick that has none (#367):
// 1. each choice, and each Engine version, read back by our own readers
//    and by libdjinterop, with no track and nothing beside it on the stick;
// 2. a player has no import to offer;
// 3. a track imported into all three through the save loop, read back,
//    and taken away again by Undo;
// 4. a stick that has a library, or a folder of one with something in it,
//    is refused and stays as it was, byte for byte;
// 5. a failed write or flush of any file, a rename that fails, and Cancel
//    leave the stick as it was;
// 6. a stick pulled at any step has a whole library or none, and creating
//    again finishes it.

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/engine.hpp>

#include "domain/imported_track.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/empty_libraries.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using infrastructure::engine::EngineSchemaGeneration;
using infrastructure::local::createEmptyLibraries;
using infrastructure::local::EmptyLibrariesChoice;
using infrastructure::local::EmptyLibrariesResult;
using infrastructure::local::whyNoEmptyLibraries;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "FAIL: " << what << "\n";
    }
}

// Every file and folder of a tree, with the files' bytes.
std::map<std::string, std::string> treeOf(const fs::path &root)
{
    std::map<std::string, std::string> tree;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        const std::string name = pathToUtf8(entry.path().lexically_relative(root));
        tree[name] = entry.is_directory() ? std::string("<folder>") : testing::fileBytes(entry.path());
    }
    return tree;
}

fs::path newStick(const std::string &name)
{
    const fs::path root = testing::scratchRoot() / "seabass_empty_libraries_test" / name;
    fs::remove_all(root);
    fs::create_directories(root / "Contents" / "Mine");
    std::ofstream(root / "Contents" / "Mine" / "song.flac", std::ios::binary) << "music";
    return root;
}

EmptyLibrariesResult create(const fs::path &root, const EmptyLibrariesChoice &choice = {},
                            const application::CancellationToken &cancel = application::CancellationToken::none())
{
    return createEmptyLibraries(pathToUtf8(root), choice, "2026-12-26", application::NullProgressReporter::instance(),
                                cancel);
}

void put(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// Each library that is there opens and is empty; one that has a file but
// does not open throws, and fails the check.
void readsBackEmpty(const fs::path &root, bool device, bool one, bool engine, const std::string &when)
{
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const std::string library = pathToUtf8(root / "Engine Library");
    check(fs::exists(root / "PIONEER" / "rekordbox" / "export.pdb") == device, when + ": export.pdb there or not");
    check(fs::exists(root / "PIONEER" / "rekordbox" / "exportLibrary.db") == one, when + ": exportLibrary.db there or not");
    check(fs::exists(root / "Engine Library") == engine, when + ": Engine Library there or not");
    try {
        if (device) {
            check(infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll().empty(), when + ": export.pdb is empty");
        }
        if (one) {
            check(infrastructure::onelibrary::OneLibraryReader(pioneer).readAll().empty(),
                  when + ": exportLibrary.db is empty");
        }
    } catch (const std::exception &e) {
        check(false, when + ": a library does not read: " + e.what());
    }
    if (engine) {
        try {
            const auto db = djinterop::engine::load_database(library);
            check(db.tracks().empty() && db.root_playlists().empty(), when + ": libdjinterop finds it empty");
        } catch (const std::exception &e) {
            check(false, when + ": libdjinterop does not read it: " + e.what());
        }
    }
}

void eachChoice()
{
    struct Row
    {
        std::string name;
        EmptyLibrariesChoice choice;
    };
    const std::vector<Row> rows = {
        {"all, Engine 3", {true, true, true, EngineSchemaGeneration::V3}},
        {"all, Engine 2", {true, true, true, EngineSchemaGeneration::V2}},
        {"all, Engine 1", {true, true, true, EngineSchemaGeneration::V1}},
        {"device", {true, false, false, EngineSchemaGeneration::V3}},
        {"device and one", {true, true, false, EngineSchemaGeneration::V3}},
        {"engine", {false, false, true, EngineSchemaGeneration::V3}},
    };
    for (const Row &row : rows) {
        const fs::path root = newStick("choice");
        const EmptyLibrariesResult made = create(root, row.choice);
        check(made.errorMessage.empty() && !made.cancelled && made.stickWritten, row.name + ": made: " + made.errorMessage);
        readsBackEmpty(root, row.choice.deviceLibrary, row.choice.oneLibrary, row.choice.engine, row.name);
        for (const auto &[name, bytes] : treeOf(root)) {
            check(name.find("seabass") == std::string::npos && name.find("-wal") == std::string::npos
                      && name.find("-journal") == std::string::npos,
                  row.name + ": left on the stick: " + name);
        }
        if (row.choice.deviceLibrary && row.choice.engine && row.choice.engineSchema != EngineSchemaGeneration::V1) {
            const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(root / "Engine Library"),
                                                                               pathToUtf8(root / "PIONEER"));
            check(state.error.empty() && state.hasEngineLibrary && state.hasRekordboxLibrary
                      && !state.playerWillOfferImport() && !made.importNotRecorded,
                  row.name + ": a player has no import to offer");
        }
        // Again: refused, and nothing changes.
        const auto before = treeOf(root);
        const EmptyLibrariesResult again = create(root, row.choice);
        check(again.errorMessage.find("already has") != std::string::npos && !again.stickWritten && treeOf(root) == before,
              row.name + ": a second creation is refused: " + again.errorMessage);
    }
    const fs::path root = newStick("choice");
    const auto before = treeOf(root);
    check(!create(root, {false, false, false}).errorMessage.empty() && !create(root, {false, true, true}).errorMessage.empty()
              && treeOf(root) == before,
          "nothing picked, or OneLibrary alone, is refused");
}

void takesAnImport()
{
    const fs::path root = newStick("import");
    check(create(root).errorMessage.empty(), "import: made");
    const fs::path source = testing::scratchRoot() / "seabass_empty_libraries_test" / "computer" / "song.flac";
    put(source, std::string(20000, 'q'));
    domain::TrackTags tags;
    tags.title = "First";
    tags.artist = "Somebody";
    tags.album = "An Album";
    tags.key = "Am";
    tags.bpm = 128.0;
    domain::AudioFormat audio;
    audio.durationSeconds = 200.0;
    audio.sampleRateHz = 44100;
    audio.bitsPerSample = 16;
    const std::string stickPath = "/Contents/Somebody/An Album/First.flac";
    const QString pioneer = gui::pathToQString(root / "PIONEER");
    const QString engine = gui::pathToQString(root / "Engine Library");
    auto change = std::make_shared<gui::ImportTrackChange>(
        pathToUtf8(source), gui::pathToQString(root), pioneer, engine,
        domain::describeImportedTrack(tags, audio, stickPath, "2026-12-26"),
        QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}, 1);
    const gui::SaveLoopResult saved = testing::saveChanges({change}, pioneer, engine);
    check(saved.error.isEmpty() && saved.appliedIds.size() == 1, "import: saved: " + saved.error.toStdString());
    const auto all = [&] {
        return std::vector<std::vector<domain::Track>>{
            infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(root / "PIONEER")).readAll(),
            infrastructure::onelibrary::OneLibraryReader(pathToUtf8(root / "PIONEER")).readAll(),
            infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(root / "Engine Library")).readAll()};
    };
    for (const auto &tracks : all()) {
        check(tracks.size() == 1 && tracks[0].title == "First" && tracks[0].artist == "Somebody" && tracks[0].bpm == 128.0
                  && tracks[0].filePath == pathToUtf8(root / "Contents" / "Somebody" / "An Album" / "First.flac"),
              "import: every library has the one track");
    }
    const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(root / "Engine Library"),
                                                                       pathToUtf8(root / "PIONEER"));
    check(state.error.empty() && !state.playerWillOfferImport(), "import: a player still has no import to offer");
    const gui::SaveLoopResult undone = testing::undoSave(saved, pioneer, engine);
    check(undone.error.isEmpty(), "import: undone: " + undone.error.toStdString());
    for (const auto &tracks : all()) {
        check(tracks.empty(), "import: Undo leaves every library empty");
    }
}

void refusesWhatIsThere()
{
    struct Row
    {
        std::string file;
        std::string says;
    };
    for (const Row &row : std::vector<Row>{{"PIONEER/rekordbox/export.pdb", "already has a rekordbox library"},
                                           {"PIONEER/rekordbox/exportLibrary.db", "already has a rekordbox library"},
                                           {"PIONEER/rekordbox/other.txt", "\"PIONEER/rekordbox\""},
                                           {"PIONEER/rekordbox", "\"PIONEER/rekordbox\""},
                                           {"Engine Library/Database2/m.db", "already has an Engine library"},
                                           {"Engine Library/m.db", "already has an Engine library"},
                                           {"Engine Library/Music/a.mp3", "\"Engine Library\""},
                                           {"Engine Library.seabass-new/Music/a.mp3", "\"Engine Library.seabass-new\""}}) {
        const fs::path root = newStick("refused");
        put(root / pathFromUtf8(row.file), "somebody's");
        const auto before = treeOf(root);
        for (const EmptyLibrariesChoice &choice :
             {EmptyLibrariesChoice{}, EmptyLibrariesChoice{true, false, false}, EmptyLibrariesChoice{false, false, true}}) {
            const EmptyLibrariesResult made = create(root, choice);
            check(made.errorMessage.find(row.says) != std::string::npos && !made.stickWritten && treeOf(root) == before,
                  "refused for " + row.file + ": " + made.errorMessage);
        }
    }
    // No reason to refuse: empty folders, a DJ's settings, a leftover of ours.
    const fs::path root = newStick("allowed");
    fs::create_directories(root / "PIONEER" / "rekordbox" / "x");
    fs::create_directories(root / "Engine Library" / "Database2");
    put(root / "PIONEER" / "MYSETTING.DAT", "settings");
    put(root / "PIONEER" / "rekordbox.seabass-new" / "exportLibrary.db", "half");
    put(root / "Engine Library.seabass-new" / "Database2" / "m.db", "half");
    // One the new library has no file for: another Engine version's.
    put(root / "Engine Library.seabass-new" / "p.db", "half");
    const EmptyLibrariesResult made = create(root);
    check(made.errorMessage.empty(), "allowed: " + made.errorMessage);
    readsBackEmpty(root, true, true, true, "allowed");
    check(testing::fileBytes(root / "PIONEER" / "MYSETTING.DAT") == "settings", "allowed: the settings stay");
    check(!fs::exists(root / "Engine Library.seabass-new") && !fs::exists(root / "PIONEER" / "rekordbox.seabass-new"),
          "allowed: the leftovers are gone");
    check(!fs::exists(root / "Engine Library" / "p.db"), "allowed: nothing of a leftover gets into the new library");

    // A library that appears while ours is on its way is not written over.
    const fs::path late = newStick("late");
    infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &step) {
        if (step == "copied") {
            put(late / "Engine Library" / "Database2" / "m.db", "somebody's");
        }
    };
    const EmptyLibrariesResult lateMade = create(late);
    infrastructure::local::emptyLibrariesStepForTesting() = {};
    check(lateMade.errorMessage.find("already has an Engine library") != std::string::npos
              && testing::fileBytes(late / "Engine Library" / "Database2" / "m.db") == "somebody's" && !fs::exists(late / "PIONEER")
              && !fs::exists(late / "Engine Library.seabass-new"),
          "late: another's library stays, ours goes: " + lateMade.errorMessage);
}

void leavesNothingHalfMade()
{
    // The files a creation writes on the stick, from one that worked.
    std::vector<std::string> files;
    {
        const fs::path root = newStick("whole");
        (void)create(root);
        for (const auto &[name, bytes] : treeOf(root)) {
            if (bytes != "<folder>" && name.rfind("Contents", 0) != 0) {
                files.push_back(pathToUtf8(pathFromUtf8(name).filename()));
            }
        }
        check(files.size() == 3, "half: export.pdb, exportLibrary.db and m.db to fail on");
    }
    for (const std::string &file : files) {
        for (const auto step : {infrastructure::DurableStep::Write, infrastructure::DurableStep::Flush}) {
            for (const int error : {ENOSPC, EIO}) {
                const fs::path root = newStick("half");
                const auto before = treeOf(root);
                const std::string stick = pathToUtf8(root);
                bool failed = false;
                infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep at) {
                    const bool now = at == step && path.rfind(stick, 0) == 0 && path.find(file) != std::string::npos;
                    failed = failed || now;
                    return now ? error : 0;
                });
                const EmptyLibrariesResult made = create(root);
                infrastructure::setDurableStepFailureForTests({});
                check(failed && !made.errorMessage.empty() && treeOf(root) == before,
                      "half: " + file + " fails: " + made.errorMessage);
                check((made.errorMessage.find("stick is full") != std::string::npos) == (error == ENOSPC),
                      "half: says whether the stick is full: " + made.errorMessage);
            }
        }
    }
    for (const std::string at : {"copied", "renamed PIONEER/rekordbox", "renamed Engine Library"}) {
        const fs::path root = newStick("half");
        const auto before = treeOf(root);
        infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &step) {
            if (step == at) {
                throw std::runtime_error("failed there");
            }
        };
        const EmptyLibrariesResult made = create(root);
        infrastructure::local::emptyLibrariesStepForTesting() = {};
        check(made.errorMessage == "failed there" && treeOf(root) == before, "half: fails after " + at);
    }
    {
        const fs::path root = newStick("half");
        const auto before = treeOf(root);
        application::CancellationToken cancel;
        infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &) { cancel.cancel(); };
        const EmptyLibrariesResult made = create(root, {}, cancel);
        infrastructure::local::emptyLibrariesStepForTesting() = {};
        check(made.cancelled && made.errorMessage.empty() && treeOf(root) == before, "half: Cancel");
    }
}

void survivesAPull()
{
    // The stick as it is at each step, and at each write before one: what
    // a pull there leaves. Each is looked at, then created on again.
    const fs::path root = newStick("pull");
    const fs::path pulled = testing::scratchRoot() / "seabass_empty_libraries_test" / "pulled";
    fs::remove_all(pulled);
    int sticks = 0;
    const auto snapshot = [&] {
        fs::create_directories(pulled);
        fs::copy(root, pulled / std::to_string(sticks++), fs::copy_options::recursive);
    };
    const std::string stick = pathToUtf8(root);
    infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
        if (path.rfind(stick, 0) == 0) {
            snapshot();
        }
        return 0;
    });
    infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &) { snapshot(); };
    const EmptyLibrariesResult made = create(root);
    infrastructure::setDurableStepFailureForTests({});
    infrastructure::local::emptyLibrariesStepForTesting() = {};
    check(made.errorMessage.empty() && sticks > 6, "pull: made, with " + std::to_string(sticks) + " moments looked at");
    int none = 0;
    int one = 0;
    int both = 0;
    for (int i = 0; i < sticks; ++i) {
        const fs::path at = pulled / std::to_string(i);
        const std::string when = "pull " + std::to_string(i);
        const bool rekordbox = fs::exists(at / "PIONEER" / "rekordbox");
        const bool engine = fs::exists(at / "Engine Library");
        ++(rekordbox && engine ? both : rekordbox || engine ? one : none);
        check(!engine || rekordbox, when + ": the rekordbox side comes first");
        readsBackEmpty(at, rekordbox, rekordbox, engine, when);
        if (!rekordbox && !engine) {
            const EmptyLibrariesResult again = create(at);
            check(again.errorMessage.empty(), when + ": creating again works: " + again.errorMessage);
            readsBackEmpty(at, true, true, true, when + ", again");
            for (const auto &[name, bytes] : treeOf(at)) {
                check(name.find("seabass-new") == std::string::npos, when + ": left on the stick: " + name);
            }
        }
    }
    check(none > 4 && one == 1 && both == 1, "pull: before, between and after");

    // Pulled before the first folder is made, the mount point still there:
    // nothing is made in it, on the computer's own disk (#308).
    for (const char *at : {"looked", "built"}) {
        const fs::path gone = newStick("gone");
        const fs::path away = pulled / (std::string("away ") + at);
        const auto before = treeOf(gone);
        infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &step) {
            if (step == at) {
                fs::rename(gone, away);
                fs::create_directory(gone);
            }
        };
        const EmptyLibrariesResult nowhere = create(gone);
        infrastructure::local::emptyLibrariesStepForTesting() = {};
        check(!nowhere.errorMessage.empty() && fs::is_empty(gone) && treeOf(away) == before,
              std::string("pull at ") + at + ": nothing is made where the stick was: " + nowhere.errorMessage);
    }

    // Another stick at its place once the rekordbox side has its name: that
    // one keeps its library.
    const fs::path first = newStick("swapped");
    const fs::path other = newStick("other");
    put(other / "PIONEER" / "rekordbox" / "export.pdb", "somebody's library");
    const auto others = treeOf(other);
    infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &step) {
        if (step == "renamed PIONEER/rekordbox") {
            fs::rename(first, pulled / "swapped away");
            fs::rename(other, first);
        }
    };
    const EmptyLibrariesResult swapped = create(first);
    infrastructure::local::emptyLibrariesStepForTesting() = {};
    check(treeOf(first) == others, "swapped: the other stick is as it was");
    check(swapped.errorMessage.find("It may still have \"PIONEER/rekordbox\", \"Engine Library.seabass-new\".")
              != std::string::npos,
          "swapped: says what the first may have: " + swapped.errorMessage);

    // A file that comes into an empty folder in the way, after the last look.
    const fs::path late = newStick("late file");
    fs::create_directories(late / "Engine Library" / "Music");
    infrastructure::local::emptyLibrariesStepForTesting() = [&](const std::string &step) {
        if (step == "renamed PIONEER/rekordbox") {
            put(late / "Engine Library" / "Music" / "late.txt", "mine");
        }
    };
    const EmptyLibrariesResult refused = create(late);
    infrastructure::local::emptyLibrariesStepForTesting() = {};
    check(!refused.errorMessage.empty() && fs::exists(late / "Engine Library" / "Music" / "late.txt")
              && !fs::exists(late / "PIONEER"),
          "late file: it stays and all of ours goes: " + refused.errorMessage);

    // Pulled before Create was pressed: a mount point is no stick.
    const fs::path mountPoint = pulled / "mount point";
    fs::create_directory(mountPoint);
    infrastructure::paths::setStickRootRuleForTesting({});
    const EmptyLibrariesResult never = create(mountPoint);
    testing::everyScratchFolderIsAStick();
    check(!never.errorMessage.empty() && !never.stickWritten && fs::is_empty(mountPoint),
          "pull before: nothing is made in a mount point: " + never.errorMessage);
}

}  // namespace

int main()
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    testing::sandboxSeabassHome(testing::scratchRoot() / "empty_libraries_home");
    testing::everyScratchFolderIsAStick();
    eachChoice();
    takesAnImport();
    refusesWhatIsThere();
    leavesNothingHalfMade();
    survivesAPull();
    fs::remove_all(testing::scratchRoot() / "seabass_empty_libraries_test");
    std::cout << (failures ? std::to_string(failures) + " failures\n" : std::string("empty_libraries_test: all passed\n"));
    return failures ? 1 : 0;
}
