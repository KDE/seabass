// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Update Backup Stick (#348) reads two whole sticks and tells what the main
// one has otherwise: made from copies of the anonymized fixture, with a
// stand-in file for each track, as the fixture has no audio.

// Before sqlite3.h, whose macros have the names of its constants.
#include "onelibrary_rows_fixture.hpp"

#include "engine_change_fixture.hpp"
#include "fixture_copy.hpp"
#include "application/path_key.hpp"
#include "gui/edit/sticks_compared.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/backup_stick_note_file.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "nothing_else_running.hpp"
#include "unread_engine_playlists_fixture.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace seabass;
using domain::NotCompared;
using domain::StickDifference;
namespace fs = std::filesystem;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

application::StickIdentity stickNamed(const std::string &serial)
{
    application::StickIdentity identity;
    identity.hardwareSerial = serial;
    identity.filesystemUuid = serial;
    identity.label = "STICK";
    return identity;
}

struct TwoSticks
{
    testing::EngineChangeStick a;
    testing::EngineChangeStick b;

    TwoSticks(const fs::path &fixture, const std::string &name)
        : a(testing::makeEngineChangeStick(fixture, name + "_a")), b(testing::makeEngineChangeStick(fixture, name + "_b"))
    {
    }

    gui::SticksCompared compare() const
    {
        // Another program wrote them, as far as the cache knows.
        for (const auto *stick : {&a, &b}) {
            gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick->root));
        }
        return gui::compareTwoSticks(a.engineUtf8(), stickNamed("A-1"), b.engineUtf8(), stickNamed("B-2"),
                                     application::NullProgressReporter::instance(), application::CancellationToken::none());
    }
};

std::string slashed(const std::string &path)
{
    return pathToGenericUtf8(pathFromUtf8(path));
}

bool isOnStick(const gui::StickToCompare &stick, const std::string &file)
{
    return slashed(file).starts_with(slashed(stick.root) + "/");
}

// From the stick's root, as OneLibrary writes it: a reader names a file with
// the system's own separators.
std::string onStick(const gui::StickToCompare &stick, const std::string &file)
{
    return slashed(file).substr(slashed(stick.root).size());
}

void writeFile(const fs::path &file, std::size_t bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << std::string(bytes, 'a');
}

// Every file of the stick, to tell that nothing is written. But for the
// lengths and sample rates measured, in Seabass's own cache: every scan
// leaves those.
std::map<std::string, std::string> contents(const testing::EngineChangeStick &stick)
{
    std::map<std::string, std::string> all;
    for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
        if (entry.is_regular_file() && entry.path() != infrastructure::paths::stickMetadataCache(stick.root)) {
            all[pathToUtf8(entry.path())] = testing::fileBytes(entry.path());
        }
    }
    return all;
}

// Calls `then` when the nth stretch of the work begins.
class AtPhase : public application::ProgressReporter
{
public:
    AtPhase(std::string label, int nth, std::function<void()> then) : m_label(std::move(label)), m_left(nth), m_then(std::move(then)) {}
    void start(const std::string &label, std::size_t) override { phase(label); }
    void phase(const std::string &label) override
    {
        if (label == m_label && --m_left == 0) {
            m_then();
        }
    }
    void tick(std::size_t) override {}
    void finish() override {}
    void warn(const std::string &) override {}

private:
    std::string m_label;
    int m_left;
    std::function<void()> m_then;
};

std::string told(const domain::StickComparison &comparison)
{
    std::string text;
    for (const StickDifference &one : comparison.differences) {
        text += "[" + one.format + " kind " + std::to_string(static_cast<int>(one.kind)) + " verdict "
            + std::to_string(static_cast<int>(one.verdict)) + " " + one.placeOnA + "]";
        if (text.size() > 600) {
            return text + "...";
        }
    }
    return text;
}

bool toldOf(const gui::SticksCompared &compared, NotCompared::Reason reason, const std::string &placeOnA)
{
    return std::any_of(compared.comparison.notCompared.begin(), compared.comparison.notCompared.end(),
                       [&](const NotCompared &one) { return one.reason == reason && one.placeOnA == placeOnA; });
}

const StickDifference *only(const gui::SticksCompared &compared)
{
    return compared.comparison.differences.size() == 1 ? &compared.comparison.differences.front() : nullptr;
}

void run(const fs::path &fixture)
{
    TwoSticks sticks(fixture, "sticks_compared");

    try {
        gui::compareTwoSticks(sticks.a.engineUtf8(), stickNamed("A-1"), pathToUtf8(sticks.b.root / "gone" / "PIONEER"),
                              stickNamed("B-2"), application::NullProgressReporter::instance(),
                              application::CancellationToken::none());
        check(false, "a stick with no library is an error");
    } catch (const std::runtime_error &e) {
        check(std::string(e.what()).starts_with("No library was found at "),
              std::string("a stick with no library is an error: ") + e.what());
    }

    // The fixture as it is: no song is there.
    gui::SticksCompared now = sticks.compare();
    require(now.main.libraries.size() == 3 && now.backup.libraries.size() == 3 && !now.main.files.empty(),
            "all three libraries of both are read");
    check(!now.main.inDoubt.empty() && now.main.inDoubt.begin()->second == "its file is not on the stick"
              && now.paired.pairing.sizesOnA.empty(),
          "without the files every track is in doubt, and why");

    std::size_t bytes = 1000;
    for (const domain::Track &file : now.main.files) {
        if (isOnStick(now.main, file.filePath) && file.streamingSource.empty()) {
            ++bytes;
            writeFile(pathFromUtf8(now.main.root + onStick(now.main, file.filePath)), bytes);
            writeFile(pathFromUtf8(now.backup.root + onStick(now.main, file.filePath)), bytes);
        }
    }
    const auto before = contents(sticks.a);
    const auto beforeOnB = contents(sticks.b);
    now = sticks.compare();
    check(now.main.inDoubt.empty() && now.backup.inDoubt.empty(), "with them none is");
    check(now.comparison.differences.empty(), "two sticks alike have no difference: " + told(now.comparison));
    check(!now.note && now.noteTrouble.empty() && !now.comparison.inCommon.tracks.empty()
              && !now.comparison.inCommon.playlists.empty(),
          "no note yet, and what they have in common is known");
    check(contents(sticks.a) == before && contents(sticks.b) == beforeOnB, "and neither stick is written");

    // A stick pulled in a save, by an earlier run of Seabass: only its note
    // there tells.
    for (const testing::EngineChangeStick *stick : {&sticks.a, &sticks.b}) {
        const std::string root = pathToUtf8(stick->root);
        const std::string backups = infrastructure::backup::backupDirForStickRoot(root);
        const auto record = infrastructure::backup::FilesystemBackupStore(backups).backup(
            {pathToUtf8(stick->root / "PIONEER" / "rekordbox" / "exportLibrary.db")}, "sync");
        require(infrastructure::backup::noteSaveInProgress(backups, {record.id}), "a note of an unfinished save");
        std::string said;
        try {
            sticks.compare();
        } catch (const std::runtime_error &e) {
            said = e.what();
        }
        check(said.starts_with("The last save to STICK did not finish"), "half a save is not compared: " + said);
        // Its record is gone, so nothing can put it back.
        require(infrastructure::backup::noteSaveInProgress(backups, {"20260924T195039-sync"}), "a note of a record that is gone");
        check(sticks.compare().comparison.differences.empty(), "one nobody can undo is no reason to refuse for good");
        fs::remove_all(pathFromUtf8(backups));
    }

    // The backup stick pulled while its files are looked for: they all read
    // as gone, and no comparison comes of it.
    {
#if defined(_WIN32)
        // Windows moves no folder with a file open in it, and Engine's
        // database is open here: rekordbox's folder goes alone.
        const fs::path taken = sticks.b.pioneer;
#else
        const fs::path taken = sticks.b.root;
#endif
        const fs::path pulled = pathFromUtf8(pathToUtf8(sticks.b.root) + "-pulled");
        AtPhase pull("Looking for the files", 2, [&] { fs::rename(taken, pulled); });
        std::string said;
        try {
            gui::compareTwoSticks(sticks.a.engineUtf8(), stickNamed("A-1"), sticks.b.engineUtf8(), stickNamed("B-2"), pull,
                                  application::CancellationToken::none());
        } catch (const std::runtime_error &e) {
            said = e.what();
        }
        require(fs::exists(pulled), "the stick was pulled: " + said);
        fs::rename(pulled, taken);
        check(said.ends_with(" was removed while it was being read. Compare again."), "a stick pulled near the end is an error: " + said);
    }

    const StickDifference *one = nullptr;

    // A track in OneLibrary, to change below.
    const auto &rows = now.main.libraries.at("onelibrary").rows;
    require(!rows.empty(), "OneLibrary has rows");
    std::string song;
    for (const domain::Track &file : now.main.files) {
        const auto sizeOf = now.paired.pairing.sizesOnA.find(domain::stickPlaceKey(
            file.filePath, now.main.root, [](const std::string &path) { return application::normalizedPathKey(path); }));
        if (sizeOf != now.paired.pairing.sizesOnA.end() && sizeOf->first == rows.front().place) {
            song = onStick(now.main, file.filePath);
        }
    }
    require(!song.empty(), "its file is known");
    const std::string place = rows.front().place;
    std::string quoted;
    for (const char c : song) {
        quoted += c == '\'' ? std::string("''") : std::string(1, c);
    }
    const auto onOneLibrary = [&](const testing::EngineChangeStick &stick, const std::string &set) {
        testing::execOnOneLibrary(pathToUtf8(stick.root), "UPDATE content SET " + set + " WHERE path = '" + quoted + "'");
    };

    std::string contentId;
    std::string analysisFile;
    for (const domain::Track &row : infrastructure::onelibrary::OneLibraryReader(pathToUtf8(sticks.a.pioneer)).readTracks()) {
        if (isOnStick(now.main, row.filePath) && onStick(now.main, row.filePath) == song) {
            contentId = row.sourceId;
            analysisFile = row.analysisFile;
        }
    }
    require(!contentId.empty(), "and its row");

    // Beat grids and waveforms are looked at in all three, and one changed is
    // told in each library that has it.
    for (const auto &[format, library] : now.main.libraries) {
        check(std::all_of(library.rows.begin(), library.rows.end(),
                          [](const domain::ComparedRow &row) {
                              return row.grid && row.waveforms && !row.gridUnread && !row.waveformsUnread;
                          })
                  && std::any_of(library.rows.begin(), library.rows.end(),
                                 [](const domain::ComparedRow &row) { return !row.grid->empty(); }),
              "every row's grid and waveforms are looked at: " + format);
    }
    const fs::path analysis = pathFromUtf8(now.main.root + analysisFile);
    // Linked to the fixture, and so to the other stick's, until it has its own.
    testing::ownAnalysisFile(analysis);
    const std::string asItWas = testing::fileBytes(analysis);
    const std::size_t beats = asItWas.find("PQTZ");
    require(beats != std::string::npos && asItWas.size() > beats + 32, "the song has a beat grid");
    std::string moved = asItWas;
    moved[beats + 24 + 7] = static_cast<char>(moved[beats + 24 + 7] ^ 1);
    std::ofstream(analysis, std::ios::binary | std::ios::trunc) << moved;
    now = sticks.compare();
    check(now.comparison.differences.size() == 2
              && std::all_of(now.comparison.differences.begin(), now.comparison.differences.end(),
                             [&](const StickDifference &one) {
                                 return one.kind == StickDifference::Kind::Grid && one.format != "engine" && one.placeOnA == place;
                             }),
          "a beat moved in the analysis file is another grid in both that name it: " + told(now.comparison));
    std::ofstream(analysis, std::ios::binary | std::ios::trunc) << asItWas.substr(0, asItWas.size() - 2);
    now = sticks.compare();
    check(now.comparison.differences.empty() && toldOf(now, NotCompared::Reason::GridUnread, place),
          "a damaged one is told and no difference: " + told(now.comparison));
    std::ofstream(analysis, std::ios::binary | std::ios::trunc) << asItWas;
    {
        TwoSticks others(fixture, "sticks_compared_engine");
        for (const domain::Track &file : now.main.files) {
            if (isOnStick(now.main, file.filePath) && file.streamingSource.empty()) {
                for (const auto *stick : {&others.a, &others.b}) {
                    writeFile(pathFromUtf8(pathToUtf8(stick->root) + onStick(now.main, file.filePath)), 1000);
                }
            }
        }
        require(testing::sqlExec(others.a.db, "UPDATE PerformanceData SET beatData = NULL WHERE trackId = (SELECT "
                                              "min(trackId) FROM PerformanceData WHERE length(beatData) > 60)"),
                "a grid taken out");
        const gui::SticksCompared inEngine = others.compare();
        one = only(inEngine);
        check(one && one->kind == StickDifference::Kind::Grid && one->format == "engine",
              "a grid taken out of the Engine library is told: " + told(inEngine.comparison));
    }

    // Another title is told, though nothing can bring it in line yet.
    onOneLibrary(sticks.a, "title = 'Put right'");
    now = sticks.compare();
    check(now.comparison.differences.empty() && now.comparison.toldOnly.size() == 1
              && now.comparison.toldOnly[0].what == domain::ToldOnly::What::Title && now.comparison.toldOnly[0].onA == "Put right"
              && now.comparison.toldOnly[0].placeOnA == place,
          "another title is told: " + told(now.comparison));
    onOneLibrary(sticks.b, "title = 'Put right'");
    check(sticks.compare().comparison.toldOnly.empty(), "and no more once it is alike");

    // OneLibrary's own word on the size is not the file's.
    onOneLibrary(sticks.a, "fileSize = 77");
    now = sticks.compare();
    check(now.paired.pairing.sizesOnA.at(place) == fs::file_size(pathFromUtf8(now.main.root + song))
              && now.comparison.differences.empty(),
          "the size is measured, not taken from OneLibrary: " + told(now.comparison));

    // Two comments: without a note nobody knows whose is the newer.
    onOneLibrary(sticks.a, "djComment = 'from A'");
    onOneLibrary(sticks.b, "djComment = 'from B'");
    now = sticks.compare();
    one = only(now);
    check(one && one->kind == StickDifference::Kind::Comment && one->verdict == StickDifference::Verdict::Ask && !one->ticked(),
          "without a note a comment is asked about: " + told(now.comparison));

    // With one it is the main stick's, or the backup's own.
    onOneLibrary(sticks.a, "djComment = 'both'");
    onOneLibrary(sticks.b, "djComment = 'both'");
    application::BackupStickNote note;
    note.mainStick = stickNamed("A-1");
    note.backup = stickNamed("B-2");
    note.updatedAtUnix = 1;
    note.writer = "test";
    note.inCommon = sticks.compare().comparison.inCommon;
    std::string error;
    const auto writeNote = [&] {
        require(infrastructure::local::writeBackupStickNote(sticks.b.root, note, [](const std::string &) {}, &error),
                "the note is written: " + error);
    };
    writeNote();
    onOneLibrary(sticks.a, "djComment = 'from A'");
    now = sticks.compare();
    one = only(now);
    check(now.note && one && one->verdict == StickDifference::Verdict::TakeFromA && one->ticked() && one->placeOnA == place,
          "with a note it is taken from the main stick: " + told(now.comparison));
    onOneLibrary(sticks.a, "djComment = 'both'");
    onOneLibrary(sticks.b, "djComment = 'at a gig'");
    now = sticks.compare();
    one = only(now);
    check(one && one->verdict == StickDifference::Verdict::BackupsOwn, "or is the backup's own: " + told(now.comparison));
    onOneLibrary(sticks.b, "djComment = 'both'");

    // Tags written on the main stick only: another size, the same song.
    const fs::path songOnA = pathFromUtf8(now.main.root + song);
    const std::size_t size = fs::file_size(songOnA);
    writeFile(songOnA, size + 500);
    onOneLibrary(sticks.a, "djComment = 'from A'");
    now = sticks.compare();
    one = only(now);
    check(one && one->verdict == StickDifference::Verdict::TakeFromA && !now.paired.pairing.leftOutOnA.contains(place),
          "a song with its tags written is still paired: " + told(now.comparison));

    // Its file gone from the main stick: said, and never "removed".
    fs::remove(songOnA);
    now = sticks.compare();
    check(now.comparison.differences.empty() && toldOf(now, NotCompared::Reason::FileInDoubt, place)
              && now.main.inDoubt.at(place) == "its file is not on the stick",
          "a song whose file is missing is told and not compared: " + told(now.comparison));
    writeFile(songOnA, size);

    // A name this computer cannot open, on the backup.
    const fs::path songOnB = pathFromUtf8(now.backup.root + song);
    infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
        return path == songOnB ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable) : std::error_code();
    };
    now = sticks.compare();
    check(std::any_of(now.comparison.notCompared.begin(), now.comparison.notCompared.end(),
                      [&](const NotCompared &one) {
                          return one.reason == NotCompared::Reason::FileInDoubt && one.placeOnB == place;
                      }),
          "a doubt about the backup's file is told");
    check(now.comparison.differences.empty() && now.main.inDoubt.empty()
              && now.backup.inDoubt.at(place)
                  == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable).message(),
          "a song the backup's name of which cannot be opened is not compared: " + told(now.comparison));
    infrastructure::doubtAboutNameForTesting = nullptr;

    // Of another stick, or damaged: no note.
    note.mainStick = stickNamed("C-3");
    writeNote();
    now = sticks.compare();
    one = only(now);
    check(!now.note && now.noteTrouble.empty() && one && one->verdict == StickDifference::Verdict::Ask,
          "another stick's note is none: " + told(now.comparison));
    std::ofstream(infrastructure::paths::stickBackupNote(sticks.b.root), std::ios::binary | std::ios::trunc) << "broken";
    now = sticks.compare();
    check(!now.note && !now.noteTrouble.empty() && only(now), "a damaged note is none, and that is said: " + now.noteTrouble);
    onOneLibrary(sticks.a, "djComment = 'both'");

    // A second file whose name differs only in capitals, on both: each is
    // paired with its own.
    std::string capitals = song;
    std::transform(capitals.begin(), capitals.end(), capitals.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    capitals.replace(0, capitals.find('/', 1), song.substr(0, song.find('/', 1)));
    if (!fs::exists(pathFromUtf8(now.main.root + capitals))) {
        for (const auto *stick : {&sticks.a, &sticks.b}) {
            const std::string root = pathToUtf8(stick->root);
            const std::string id = testing::copyOneLibraryRow(root, contentId);
            testing::execOnOneLibrary(root, "UPDATE content SET path = '" + capitals + "' WHERE content_id = " + id);
            writeFile(pathFromUtf8(root + capitals), 77);
        }
        now = sticks.compare();
        check(!now.paired.pairing.leftOutOnA.contains(place) && now.comparison.differences.empty()
                  && toldOf(now, NotCompared::Reason::TwoRows, place),
              "two names apart in capitals are each their own: " + told(now.comparison));

        // Each stick has a third spelling the other has not.
        std::string third = capitals;
        std::string fourth = capitals;
        const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
        const std::size_t name = capitals.rfind('/') + 1;  // path-ok: a file's path
        const std::size_t letter = capitals.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ", name);
        const std::size_t next = capitals.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ", letter + 1);
        require(next != std::string::npos, "two letters to spell otherwise");
        third[letter] = lower(third[letter]);
        fourth[next] = lower(fourth[next]);
        for (const auto &[stick, spelled] : {std::pair(&sticks.a, third), std::pair(&sticks.b, fourth)}) {
            const std::string root = pathToUtf8(stick->root);
            testing::execOnOneLibrary(root, "UPDATE content SET path = '" + spelled + "' WHERE path = '" + capitals + "'");
            fs::rename(pathFromUtf8(root + capitals), pathFromUtf8(root + spelled));
        }
        now = sticks.compare();
        std::string why;
        for (const auto &[at, reason] : now.paired.whyLeftOut) {
            why += reason + "|";
        }
        check(why.find("left out") != std::string::npos && why.find("by hand") == std::string::npos,
              "why one is left out, without the advice of Playlist Export: " + why);
    } else {
        std::cout << "NOT CHECKED: names apart in capitals, this disk takes them for one file" << std::endl;
    }

    // The songs in Engine's playlists do not read on one stick (#643). Its
    // playlists have their names all the same, and looked empty: every song
    // of the other stick's was a difference.
    for (const bool onMain : {true, false}) {
        const std::string which = onMain ? "the main stick" : "the backup";
        testing::UnreadEnginePlaylists damage(onMain ? sticks.a.db : sticks.b.db);
        now = sticks.compare();
        check((onMain ? now.main : now.backup).libraries.at("engine").playlistsUnread
                  && !(onMain ? now.backup : now.main).libraries.at("engine").playlistsUnread
                  && !(onMain ? now.main : now.backup).libraries.at("onelibrary").playlistsUnread,
              "unread playlists of Engine on " + which + " are known, and of nothing else");
        check(std::none_of(now.comparison.differences.begin(), now.comparison.differences.end(),
                           [](const StickDifference &one) {
                               return one.format == "engine"
                                   && (one.kind == StickDifference::Kind::Playlist || one.kind == StickDifference::Kind::Member
                                       || one.kind == StickDifference::Kind::Order
                                       || one.kind == StickDifference::Kind::PlaylistRenamed);
                           }),
              "and are no difference: " + told(now.comparison));
        check(std::any_of(now.comparison.notCompared.begin(), now.comparison.notCompared.end(),
                          [](const NotCompared &one) {
                              return one.reason == NotCompared::Reason::PlaylistsUnread && one.format == "engine";
                          }),
              "but told as not compared");
        damage.putBack();
    }

    // One library of the backup cannot be read; the others are compared.
    std::ofstream(pathFromUtf8(sticks.b.db), std::ios::binary | std::ios::trunc) << std::string(8192, 'x');
    now = sticks.compare();
    check(now.backup.libraries.at("engine").unreadable && now.comparison.differences.empty()
              && std::any_of(now.comparison.notCompared.begin(), now.comparison.notCompared.end(),
                             [](const NotCompared &told) {
                                 return told.reason == NotCompared::Reason::LibraryUnreadable && told.format == "engine";
                             })
              && now.comparison.inCommon.playlists.contains("onelibrary"),
          "an unreadable library is told, never taken for an empty one: " + told(now.comparison));

    application::CancellationToken cancelled;
    cancelled.cancel();
    bool stopped = false;
    try {
        gui::readStickToCompare(sticks.a.engineUtf8(), application::NullProgressReporter::instance(), cancelled);
    } catch (const application::OperationCancelled &) {
        stopped = true;
    }
    check(stopped, "a cancel ends the read");
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    require(argc == 2, "the fixture library is named");
    run(pathFromUtf8(argv[1]));
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
