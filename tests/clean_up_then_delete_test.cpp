// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rig's W8 on a folder laid out as a stick: Clean Up saved through the
// stick's real edit session, and the files it orphans then deleted by it.
//
// The stick is a copy of tests/fixtures/one_stick_two_catalogs (Device
// Library, Device Library Plus and Engine), which has no duplicates of its
// own: three of its tracks get a second copy, a file of its own with a row
// in every catalog. Two of the three groups are cleaned up, the third is
// left unticked.
//
// - Clean Up's Save removes the two groups' extra rows from every catalog,
//   lists their files as waiting to be deleted, and deletes nothing.
// - Delete's Save removes exactly those files; nothing else on the stick
//   outside Seabass's own folder is gone, the unticked group's included.
// - Undo Last Save does not bring the files back (a deletion is for good,
//   and the app does not promise otherwise), nor does it list them again.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/local_restore.hpp"
#include "fixture_copy.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "leaves_alone_change.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"
#include "unread_engine_playlists_fixture.hpp"
#include "wal_left_behind.hpp"

// Last: its macros clash with sqlcipher_dyn.hpp's constants, as in qml_test_main.cpp.
#include <sqlite3.h>

using seabass::gui::CleanupPlanListModel;
using seabass::gui::MissingFilesWide;
using seabass::gui::AroundMissing;
using seabass::gui::PlannedAroundMissing;
using seabass::gui::aroundMissingHeldText;
using seabass::gui::planAroundMissingFiles;
using seabass::gui::CleanupController;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::PendingDeletionListModel;
using seabass::gui::pathFromQString;
using seabass::gui::pathToQString;
namespace fs = std::filesystem;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;

namespace
{

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

std::string text(const std::set<std::string> &paths)
{
    std::string out;
    for (const auto &p : paths) {
        out += (out.empty() ? "" : ", ") + p;
    }
    return "[" + out + "]";
}

void expectSame(const std::set<std::string> &got, const std::set<std::string> &expected, const std::string &what)
{
    if (got != expected) {
        fail(what + ": got " + text(got) + ", expected " + text(expected));
    }
}

// Every file on the stick but Seabass's own folder (backups, lists, logs)
// and SQLite's side files, relative to its root.
std::set<std::string> filesOn(const fs::path &stick)
{
    std::set<std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(stick)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string relative = pathToUtf8(entry.path().lexically_relative(stick).generic_u8string());
        const auto endsWith = [&relative](const std::string &end) {
            return relative.size() >= end.size() && relative.compare(relative.size() - end.size(), end.size(), end) == 0;
        };
        if (relative.rfind("Seabass/", 0) != 0 && !endsWith("-wal") && !endsWith("-shm") && !endsWith("-journal")) {
            files.insert(relative);
        }
    }
    return files;
}

// Which of the stick's three catalogs name `file`, one letter each:
// Device Library (r), Device Library Plus (o), Engine (e).
std::string catalogsNaming(const fs::path &stick, const fs::path &file)
{
    namespace infra = seabass::infrastructure;
    infra::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    infra::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(stick / "PIONEER"));
    infra::engine::LibdjinteropEngineReader engine(pathToUtf8(stick / "Engine Library"));
    const auto names = [&file](const std::vector<seabass::domain::Track> &tracks) {
        for (const auto &t : tracks) {
            std::error_code ec;
            const fs::path named = pathFromUtf8(t.filePath);
            if (named.lexically_normal() == file.lexically_normal() || fs::equivalent(named, file, ec)) {
                return true;
            }
        }
        return false;
    };
    std::string out;
    out += names(seabass::application::ScanLibrary(rekordbox).execute()) ? "r" : "";
    out += names(seabass::application::ScanLibrary(oneLibrary).execute()) ? "o" : "";
    out += names(seabass::application::ScanLibrary(engine).execute()) ? "e" : "";
    return out;
}

struct Pair {
    std::string title;
    fs::path original;
    fs::path copy;
};

void plant(const fs::path &file, std::uint64_t bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << 'a';
    fs::resize_file(file, bytes);
}

// Gives three tracks all three catalogs name a second copy in each.
std::vector<Pair> addDuplicates(const fs::path &stick)
{
    namespace infra = seabass::infrastructure;
    infra::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    const auto tracks = seabass::application::ScanLibrary(rekordbox).execute();

    sqlite3 *engine = nullptr;
    if (sqlite3_open(pathToUtf8(stick / "Engine Library" / "Database2" / "m.db").c_str(), &engine) != SQLITE_OK) {
        fail("could not open the Engine database");
    }
    infra::rekordbox::PdbRowWriter pdb(pathToUtf8(stick / "PIONEER" / "rekordbox" / "export.pdb"));
    infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(stick / "PIONEER"));

    std::vector<Pair> pairs;
    std::set<std::string> titles;
    for (const auto &track : tracks) {
        if (pairs.size() == 3) {
            break;
        }
        const fs::path original = pathFromUtf8(track.filePath);
        if (track.title.empty() || track.durationSeconds <= 0 || original.extension() != ".mp3" || !titles.insert(track.title).second) {
            continue;
        }
        const std::string name = pathToUtf8(original.filename());
        // The fixture's rows record no file size.
        const std::uint64_t bytes = track.fileSizeBytes > 0 ? track.fileSizeBytes : 4000000;
        plant(original, bytes);
        if (catalogsNaming(stick, original) != "roe") {
            continue;
        }
        const fs::path copy = stick / "Contents" / "second copy" / original.filename();
        plant(copy, bytes);
        const std::string onStick = "/Contents/second copy/" + name;

        infra::rekordbox::PdbRowWriter::NewTrack row;
        row.pathOnStick = onStick;
        row.title = track.title;
        row.artist = track.artist;
        row.durationSeconds = track.durationSeconds;
        row.fileSizeBytes = bytes;
        row.date = "2026-12-22";
        pdb.addTrack(row);

        infra::onelibrary::OneLibraryCueWriter::NewTrack plus;
        plus.filePath = pathToUtf8(copy);
        plus.title = track.title;
        plus.artist = track.artist;
        plus.lengthSeconds = track.durationSeconds;
        plus.fileSizeBytes = bytes;
        plus.date = "2026-12-22";
        oneLibrary.addTrack(plus);

        const std::string columns =
            "albumArtId, rating, fileType, isAnalyzed, dateCreated, dateAdded, isAvailable, "
            "isMetadataOfPackedTrackChanged, isPerfomanceDataOfPackedTrackChanged, isMetadataImported, pdbImportKey, "
            "isBeatGridLocked, originDatabaseUuid, streamingFlags, explicitLyrics, lastEditTime, isPlayed";
        char *sql = sqlite3_mprintf(
            "INSERT INTO Track (length, fileBytes, path, filename, title, artist, %s) "
            "SELECT length, fileBytes, %Q, %Q, title, artist, %s FROM Track WHERE filename = %Q LIMIT 1;",
            columns.c_str(), ("../Contents/second copy/" + name).c_str(), name.c_str(), columns.c_str(), name.c_str());
        char *error = nullptr;
        if (sqlite3_exec(engine, sql, nullptr, nullptr, &error) != SQLITE_OK || sqlite3_changes(engine) != 1) {
            fail(std::string("could not add the Engine row: ") + (error ? error : "no row to copy"));
        }
        sqlite3_free(sql);
        pairs.push_back({track.title, original, copy});
    }
    if (!pdb.commit()) {
        fail("export.pdb was not written: " + pdb.commitRefusal());
    }
    sqlite3_close(engine);
    if (pairs.size() != 3) {
        fail("the fixture has fewer than three tracks in all three catalogs");
    }
    return pairs;
}

QVariantMap waitForSave(QSignalSpy &finished)
{
    if (!seabass::tests::waitUntil([&] { return finished.count() > 0; }) || finished.count() != 1) {
        fail("the save never finished");
    }
    return finished.takeFirst().at(0).toMap();
}

void waitIdle(const CleanupController &controller)
{
    if (!seabass::tests::waitUntil([&] { return !controller.busy(); })) {
        fail("the controller never went idle");
    }
}

std::set<std::string> listed(CleanupController &controller, const fs::path &stick)
{
    controller.refreshPendingDeletions();
    const PendingDeletionListModel *model = controller.pendingDeletionsModel();
    std::set<std::string> paths;
    for (int row = 0; row < model->rowCount(); ++row) {
        const fs::path file = pathFromQString(
            model->data(model->index(row), PendingDeletionListModel::FilePathRole).toString());
        paths.insert(pathToUtf8(file.lexically_relative(stick).generic_u8string()));
    }
    return paths;
}

// The fixture laid out at `stick`, and one of its tracks that all three
// catalogs list, its file planted.
seabass::domain::Track stickWithOneTrack(const fs::path &stick)
{
    namespace infra = seabass::infrastructure;
    fs::create_directories(stick);
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs";
    std::error_code ec;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
    if (ec) {
        fail("could not copy the fixture: " + ec.message());
    }
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    infra::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    for (const auto &track : seabass::application::ScanLibrary(rekordbox).execute()) {
        const fs::path file = pathFromUtf8(track.filePath);
        if (!track.title.empty() && !track.artist.empty() && track.durationSeconds > 0 && file.extension() == ".mp3") {
            plant(file, 4000000);
            if (catalogsNaming(stick, file) == "roe") {
                return track;
            }
        }
    }
    fail("the fixture has no track in all three catalogs");
}

// Two files whose paths differ only in letter case, which a case-sensitive or
// exFAT stick can hold (#432). export.pdb lists the one that is a copy of a
// track; Device Library Plus lists the other, a track of its own, which
// export.pdb may list too. From the scan to Save: only the copy goes.
void otherSpellingStays(const fs::path &scratch, bool deviceLibraryListsBoth)
{
    namespace infra = seabass::infrastructure;
    const std::string what = deviceLibraryListsBoth ? "export.pdb lists both spellings" : "export.pdb lists one spelling";
    const fs::path stick = fs::canonical(scratch) / (deviceLibraryListsBoth ? "STICK-both" : "STICK-one");
    const seabass::domain::Track original = stickWithOneTrack(stick);
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engineDir = stick / "Engine Library";
    const std::string copyName = "second copy.mp3";
    const std::string otherName = "Second Copy.mp3";
    const std::string standInName = "Second Copz.mp3";
    const fs::path folder = stick / "Contents" / "spellings";
    const fs::path copy = folder / copyName;
    const fs::path other = folder / otherName;
    plant(copy, 4000000);
    if (fs::exists(other)) {
        std::cout << "SKIPPED on a disk that ignores letter case: " << what << std::endl;
        return;
    }
    plant(other, 4000000);
    {
        infra::rekordbox::PdbRowWriter pdb(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        infra::rekordbox::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/Contents/spellings/" + copyName;
        row.title = original.title;
        row.artist = original.artist;
        row.durationSeconds = static_cast<int>(original.durationSeconds);
        row.fileSizeBytes = 4000000;
        row.date = "2026-12-24";
        pdb.addTrack(row);
        // The writer takes no second name that differs only in case, so the
        // row goes in under a stand-in of the same length, patched below.
        if (deviceLibraryListsBoth) {
            row.pathOnStick = "/Contents/spellings/" + standInName;
            row.title = "Another track";
            pdb.addTrack(row);
        }
        if (!pdb.commit()) {
            fail("export.pdb was not written: " + pdb.commitRefusal());
        }
        infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(pioneer));
        infra::onelibrary::OneLibraryCueWriter::NewTrack plus;
        plus.filePath = pathToUtf8(other);
        plus.title = "Another track";
        plus.artist = original.artist;
        plus.lengthSeconds = static_cast<int>(original.durationSeconds);
        plus.fileSizeBytes = 4000000;
        plus.date = "2026-12-24";
        oneLibrary.addTrack(plus);
    }
    if (deviceLibraryListsBoth) {
        const fs::path exportPdb = pioneer / "rekordbox" / "export.pdb";
        std::ifstream in(exportPdb, std::ios::binary);
        std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        in.close();
        std::size_t patched = 0;
        for (auto at = bytes.find(standInName); at != std::string::npos; at = bytes.find(standInName, at)) {
            bytes.replace(at, otherName.size(), otherName);
            ++patched;
        }
        if (patched == 0) {
            fail(what + ": the stand-in name is not in export.pdb");
        }
        std::ofstream(exportPdb, std::ios::binary | std::ios::trunc) << bytes;
    }
    const std::string otherBefore = deviceLibraryListsBoth ? "ro" : "o";
    if (catalogsNaming(stick, other) != otherBefore || catalogsNaming(stick, copy) != "r") {
        fail(what + ": the rows are not as planted: \"" + catalogsNaming(stick, other) + "\", \""
             + catalogsNaming(stick, copy) + "\"");
    }

    // Act
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(pathToQString(pioneer));
    auto *session = registry->openSession(libraryId, QStringLiteral("STICK"), pathToQString(pioneer),
                                          pathToQString(engineDir));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    const auto &plans = controller.plansModel()->plans();
    if (plans.size() != 1 || plans[0].toRemove.size() != 1) {
        fail(what + ": expected the one group with one copy, got " + std::to_string(plans.size()) + " "
             + controller.errorMessage().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    session->save();
    const QVariantMap cleaned = waitForSave(saved);
    waitIdle(controller);

    // Assert
    if (!cleaned.value("error").toString().isEmpty()) {
        fail(what + ": Clean Up's save: " + cleaned.value("error").toString().toStdString());
    }
    if (catalogsNaming(stick, other) != otherBefore) {
        fail(what + ": the other file lost a row, named by \"" + catalogsNaming(stick, other) + "\"");
    }
    if (!catalogsNaming(stick, copy).empty() || catalogsNaming(stick, pathFromUtf8(original.filePath)) != "roe") {
        fail(what + ": the copy's row did not go, or the kept file lost one");
    }
    expectSame(listed(controller, stick), {"Contents/spellings/" + copyName}, what + ": waiting to be deleted");
    registry->closeSession(libraryId);
    std::cout << "a file spelled like the removed copy keeps its rows, " << what << " OK\n";
}

// A copy listed under two spellings, one of which cannot be looked at:
// whether they are one file cannot be told, so Clean Up offers nothing (#432).
void unsureSpellingNotOffered(const fs::path &scratch)
{
    namespace infra = seabass::infrastructure;
    const fs::path stick = fs::canonical(scratch) / "STICK-unsure";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    const fs::path pioneer = stick / "PIONEER";
    const fs::path copy = stick / "Contents" / "spellings" / "second copy.mp3";
    const fs::path other = stick / "Contents" / "spellings" / "Second Copy.mp3";
    // The rows are written while both files are there.
    plant(copy, 4000000);
    plant(other, 4000000);
    {
        infra::rekordbox::PdbRowWriter pdb(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        infra::rekordbox::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/Contents/spellings/second copy.mp3";
        row.title = original.title;
        row.artist = original.artist;
        row.durationSeconds = static_cast<int>(original.durationSeconds);
        row.fileSizeBytes = 4000000;
        row.date = "2026-12-24";
        pdb.addTrack(row);
        if (!pdb.commit()) {
            fail("export.pdb was not written: " + pdb.commitRefusal());
        }
        infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(pioneer));
        infra::onelibrary::OneLibraryCueWriter::NewTrack plus;
        plus.filePath = pathToUtf8(other);
        plus.title = original.title;
        plus.artist = original.artist;
        plus.lengthSeconds = static_cast<int>(original.durationSeconds);
        plus.fileSizeBytes = 4000000;
        plus.date = "2026-12-24";
        oneLibrary.addTrack(plus);
    }
    fs::remove(other);
    if (!seabass::testing::makeUnlookable(copy)) {
        return;
    }

    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (!controller.errorMessage().isEmpty() || !controller.plansModel()->plans().empty()) {
        fail("a group whose files cannot be told apart is offered: "
             + std::to_string(controller.plansModel()->plans().size()) + " "
             + controller.errorMessage().toStdString());
    }
    std::cout << "a group whose files cannot be told apart is not offered OK\n";
}

// A copy of one song in two files, "kept" the larger and so the one a clean-up
// keeps. export.pdb names it `deviceLibrary` and lists the other file too;
// Device Library Plus names it `deviceLibraryPlus` (no row if empty). On disk
// it is `onDisk` (no file if empty).
struct KeptSpelling
{
    std::string deviceLibrary;
    std::string deviceLibraryPlus;
    std::string onDisk;
};

void plantKeptAndCopy(const fs::path &stick, const seabass::domain::Track &original, const KeptSpelling &kept,
                      const std::string &folderName = "spellings", const std::string &title = "Spelled track")
{
    namespace infra = seabass::infrastructure;
    const fs::path pioneer = stick / "PIONEER";
    const fs::path folder = stick / "Contents" / folderName;
    const fs::path copy = folder / "other copy.mp3";
    fs::create_directories(folder);
    plant(copy, 3000000);
    if (!kept.onDisk.empty()) {
        plant(folder / kept.onDisk, 4000000);
    }
    infra::rekordbox::PdbRowWriter pdb(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
    infra::rekordbox::PdbRowWriter::NewTrack row;
    row.title = title;
    row.artist = original.artist;
    row.durationSeconds = static_cast<int>(original.durationSeconds);
    row.date = "2026-12-24";
    row.pathOnStick = "/Contents/" + folderName + "/" + kept.deviceLibrary;
    row.fileSizeBytes = 4000000;
    row.bitrate = 320;
    pdb.addTrack(row);
    row.pathOnStick = "/Contents/" + folderName + "/other copy.mp3";
    row.fileSizeBytes = 3000000;
    row.bitrate = 128;
    pdb.addTrack(row);
    if (!pdb.commit()) {
        fail("export.pdb was not written: " + pdb.commitRefusal());
    }
    if (!kept.deviceLibraryPlus.empty()) {
        infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(pioneer));
        infra::onelibrary::OneLibraryCueWriter::NewTrack plus;
        plus.filePath = pathToUtf8(folder / kept.deviceLibraryPlus);
        plus.title = row.title;
        plus.artist = row.artist;
        plus.lengthSeconds = row.durationSeconds;
        plus.fileSizeBytes = 4000000;
        plus.date = "2026-12-24";
        // The writer takes no row for a file that is not there.
        const fs::path named = folder / kept.deviceLibraryPlus;
        const bool dead = !fs::exists(named);
        if (dead) {
            plant(named, 4000000);
        }
        oneLibrary.addTrack(plus);
        if (dead) {
            fs::remove(named);
        }
    }
}

// From the scan on: the group is not offered, the page is told, and the other
// copy keeps its row. Offered, it is saved first, so that the failure says
// what a clean-up would have done.
void expectHeld(const fs::path &stick, const std::string &what, const std::string &said)
{
    const fs::path pioneer = stick / "PIONEER";
    const fs::path copy = stick / "Contents" / "spellings" / "other copy.mp3";
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(pathToQString(pioneer));
    auto *session = registry->openSession(libraryId, QStringLiteral("STICK"), pathToQString(pioneer),
                                          pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (!controller.errorMessage().isEmpty()) {
        fail(what + ": the scan: " + controller.errorMessage().toStdString());
    }
    if (!controller.plansModel()->plans().empty()) {
        controller.setAllIncluded(true);
        controller.apply();
        session->save();
        waitForSave(saved);
        waitIdle(controller);
        fail(what + ": offered; after the save the other copy is named by \"" + catalogsNaming(stick, copy)
             + "\"" + (listed(controller, stick).count("Contents/spellings/other copy.mp3") != 0
                           ? " and its file is listed for deletion"
                           : ""));
    }
    const std::string note = controller.audioComparisonNote().toStdString();
    if (controller.groupsLeftOut() != 1 || note.find("\"Spelled track\"") == std::string::npos
        || note.find(said) == std::string::npos || note.find("add it again") != std::string::npos) {
        fail(what + ": the page is told " + std::to_string(controller.groupsLeftOut()) + " groups: " + note);
    }
    std::cout << what << " is not offered OK\n";
}

// #434: one library names the kept file by a spelling that opens nothing (on a
// disk that tells spellings apart), so the two rows fold into one file.
void deadRowNotOffered(const fs::path &scratch, bool deadInDeviceLibrary)
{
    const std::string what = deadInDeviceLibrary ? "a dead row in export.pdb beside the kept file"
                                                 : "a dead row in Device Library Plus beside the kept file";
    const fs::path stick = fs::canonical(scratch) / (deadInDeviceLibrary ? "STICK-dead-dl" : "STICK-dead-plus");
    const seabass::domain::Track original = stickWithOneTrack(stick);
    const fs::path folder = stick / "Contents" / "spellings";
    plantKeptAndCopy(stick, original,
                     {deadInDeviceLibrary ? "Kept.mp3" : "kept.mp3", deadInDeviceLibrary ? "kept.mp3" : "Kept.mp3",
                      "kept.mp3"});
    if (fs::exists(folder / "Kept.mp3")) {
        std::cout << "SKIPPED on a disk that ignores letter case: " << what << std::endl;
        return;
    }
    expectHeld(stick, what, "spell a file name in different ways");
}

// #435: both libraries' spellings open the one file, which the folder lists
// under a third. It is one file, so the group is offered: the other copy goes,
// and the file both rows open stays.
//
// On a disk that tells letter case apart neither spelling opens anything:
// "KEPT.mp3" is a file of its own that no library lists. The two rows still
// fold into one copy, and that copy, the one a clean-up would keep, has no
// file, so the group is not offered (#434).
void thirdSpellingOffered(const fs::path &scratch)
{
    const std::string what = "a third spelling on disk";
    const fs::path stick = fs::canonical(scratch) / "STICK-third";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    const fs::path folder = stick / "Contents" / "spellings";
    plantKeptAndCopy(stick, original, {"Kept.mp3", "kept.mp3", "KEPT.mp3"});
    // The two halves cover each other: Mac and Windows run this one, and
    // Linux runs onelibrary_cue_writer_test's case #444 setups with two
    // spellings on disk, which need a disk that tells letter case apart. All
    // three platforms run before a push; either half skipped on every
    // platform would be a fault.
    if (!fs::exists(folder / "kept.mp3")) {
        if (!fs::exists(folder / "KEPT.mp3")) {
            fail(what + ": the planted file is not there");
        }
        // Kept another way round (#438), the file the libraries mean could
        // be listed for deletion as a stray.
        expectHeld(stick, what + ", where no library's spelling opens it",
                   "is not on the stick, but a file whose name differs from it only in letter case");
        if (!fs::exists(folder / "KEPT.mp3") || !fs::exists(folder / "other copy.mp3")) {
            fail(what + ": a file went from the stick");
        }
        return;
    }
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (controller.plansModel()->plans().size() != 1 || controller.groupsLeftOut() != 0) {
        fail(what + ": not offered: " + controller.audioComparisonNote().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    session->save();
    waitForSave(saved);
    waitIdle(controller);
    const std::string copyNamed = catalogsNaming(stick, folder / "other copy.mp3");
    const std::string keptNamed = catalogsNaming(stick, folder / "KEPT.mp3");
    const std::set<std::string> deletable = listed(controller, stick);
    if (!copyNamed.empty() || keptNamed != "ro" || deletable.size() != 1
        || deletable.count("Contents/spellings/other copy.mp3") != 1) {
        std::string all;
        for (const std::string &file : deletable) {
            all += " [" + file + "]";
        }
        fail(what + ": after the save the other copy is named by \"" + copyNamed + "\", the kept file by \"" + keptNamed
             + "\", and listed for deletion:" + all);
    }
    std::cout << what << " is one file OK\n";
}

// The export.pdb row ids of the two planted copies.
QStringList spelledRows(const fs::path &stick)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    QStringList ids;
    for (const auto &track : seabass::application::ScanLibrary(rekordbox).execute()) {
        if (track.title == "Spelled track") {
            ids << QString::fromStdString(track.sourceId);
        }
    }
    return ids;
}

void planByHand(CleanupController &controller, const fs::path &stick, const std::string &what)
{
    const QStringList ids = spelledRows(stick);
    if (ids.size() != 2) {
        fail(what + ": expected the two planted rows, got " + std::to_string(ids.size()));
    }
    controller.planManualMerge(QStringLiteral("rekordbox"), pathToQString(stick / "PIONEER"), ids[0], ids[1]);
    waitIdle(controller);
}

// #434: the copy a clean-up would keep, the better one by its row, has no file,
// or one that cannot be read. No spelling is involved, and the other copy is
// the one that plays.
void keptFileNotOffered(const fs::path &scratch, bool unreadable)
{
    const std::string what = unreadable ? "a kept copy whose file cannot be read" : "a kept copy whose file is missing";
    const std::string said = unreadable ? "could not be read" : "is not on the stick";
    const fs::path stick = fs::canonical(scratch) / (unreadable ? "STICK-unreadable" : "STICK-missing");
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", unreadable ? "kept.mp3" : ""});
    if (unreadable) {
        // A link that leads to itself: something is there, and no look at it
        // says what.
        const fs::path kept = stick / "Contents" / "spellings" / "kept.mp3";
        fs::remove(kept);
        std::error_code ec;
        fs::create_symlink(kept, kept, ec);
        if (ec) {
            std::cout << "SKIPPED where a link cannot be made: " << what << std::endl;
            return;
        }
    }
    expectHeld(stick, what, said);

    CleanupController controller;
    planByHand(controller, stick, what);
    if (!controller.plansModel()->plans().empty()
        || !controller.errorMessage().contains(QString::fromStdString(said))) {
        fail(what + ": picked by hand, planned " + std::to_string(controller.plansModel()->plans().size()) + " "
             + controller.errorMessage().toStdString());
    }
    std::cout << what << " is not planned by hand either OK\n";
}

// #477: a file of the group, the kept one or the copy, that a Mac cannot open
// or cannot tell from another: not offered, not planned by hand, and left at
// Save when the doubt comes later.
void nameInDoubtNotOffered(const fs::path &scratch, bool twins, bool keptOne)
{
    namespace infra = seabass::infrastructure;
    const std::string what = std::string(twins ? "two names a Mac takes for one, " : "a name a Mac cannot open, ")
        + (keptOne ? "the kept copy's" : "the other copy's");
    const std::string said = twins ? "cannot tell them apart" : "this Mac cannot open it";
    const fs::path stick = fs::canonical(scratch) / (std::string("STICK-doubt") + (twins ? "-twins" : "") + (keptOne ? "-kept" : ""));
    const seabass::domain::Track original = stickWithOneTrack(stick);
    // One that cannot be opened reads as no file at all.
    plantKeptAndCopy(stick, original, {"kept.mp3", "", !twins && keptOne ? "" : "kept.mp3"});
    const std::string doubted = keptOne ? "kept.mp3" : "other copy.mp3";
    const auto doubt = [&] {
        infra::doubtAboutNameForTesting = [=](const fs::path &path) {
            return path.filename() == doubted
                ? infra::nameTroubleCode(twins ? infra::NameTrouble::Twins : infra::NameTrouble::Unopenable)
                : std::error_code();
        };
    };
    doubt();
    expectHeld(stick, what, doubted + ": ");
    {
        CleanupController controller;
        planByHand(controller, stick, what);
        if (!controller.plansModel()->plans().empty()
            || !controller.errorMessage().contains(QString::fromStdString(said))) {
            fail(what + ": picked by hand: " + controller.errorMessage().toStdString());
        }
    }
    infra::doubtAboutNameForTesting = nullptr;
    if (!twins && keptOne) {
        plant(stick / "Contents" / "spellings" / "kept.mp3", 4000000);
    }
    const fs::path pioneer = stick / "PIONEER";
    const fs::path copy = stick / "Contents" / "spellings" / "other copy.mp3";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (controller.plansModel()->plans().size() != 1) {
        fail(what + ": without the doubt the group is not offered: " + controller.audioComparisonNote().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    const std::string before = catalogsNaming(stick, copy);
    doubt();
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    infra::doubtAboutNameForTesting = nullptr;
    const std::string notes = summary.value(QStringLiteral("notes")).toString().toStdString();
    if (catalogsNaming(stick, copy) != before || spelledRows(stick).size() != 2
        || listed(controller, stick).count("Contents/spellings/other copy.mp3") != 0
        || notes.find("\"Spelled track\" was left as it was") == std::string::npos || notes.find(said) == std::string::npos) {
        fail(what + ": the save: " + notes);
    }
    std::cout << what << " is left alone OK\n";
}

// #444: the scan asks OneLibrary about the copy each group would keep on a
// copy of the database. The stick's files stay as they were, to the byte and
// the time, with a -wal a player left there too: it is not folded in, and no
// -shm is made. And while a backup holds the stick, which refuses every open
// for writing, the group is still offered.
void scanLeavesTheStickAlone(const fs::path &scratch)
{
    const std::string what = "a scan of a stick with a -wal";
    const fs::path stick = fs::canonical(scratch) / "STICK-wal";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", "kept.mp3"});
    const fs::path pioneer = stick / "PIONEER";
    namespace ol = seabass::infrastructure::onelibrary;
    const std::string libraryDb = ol::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
    {
        const ol::SqlCipherLibrary lib;
        {
            ol::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(ol::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA journal_mode=WAL;");
        }
        seabass::testing::WalLeftBehind left(pathFromUtf8(libraryDb));
        {
            ol::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(ol::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA wal_autocheckpoint=0;");
            db.exec("UPDATE content SET djComment = 'left by a player' WHERE content_id = (SELECT min(content_id) "
                    "FROM content);");
            left.takeLog();
        }
        left.leaveAsPulled();
    }
    const auto everyFile = [&] {
        std::map<std::string, std::pair<std::string, fs::file_time_type>> files;
        for (const auto &entry : fs::recursive_directory_iterator(stick)) {
            if (entry.is_regular_file()) {
                std::ifstream in(entry.path(), std::ios::binary);
                files[pathToUtf8(entry.path().lexically_relative(stick).generic_u8string())] = {
                    std::string(std::istreambuf_iterator<char>(in), {}), fs::last_write_time(entry.path())};
            }
        }
        return files;
    };
    const auto offered = [&](const std::string &when) {
        CleanupController controller;
        controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
        waitIdle(controller);
        if (controller.plansModel()->plans().size() != 1 || controller.groupsLeftOut() != 0) {
            fail(what + " " + when + ": " + std::to_string(controller.plansModel()->plans().size())
                 + " groups offered, " + std::to_string(controller.groupsLeftOut()) + " left out");
        }
    };
    const auto before = everyFile();
    offered("");
    const auto after = everyFile();
    for (const auto &[file, was] : before) {
        const auto now = after.find(file);
        if (now == after.end() || now->second != was) {
            fail(what + ": the scan changed " + file);
        }
    }
    for (const auto &[file, now] : after) {
        if (before.count(file) == 0) {
            fail(what + ": the scan made " + file);
        }
    }
    {
        const auto backup = seabass::infrastructure::holdStickForJob(stick, "backup");
        offered("while a backup holds it");
    }
    std::cout << what << " leaves it as it was, and offers the group while a backup holds it OK" << std::endl;
}

// #434: with both files there, or neither, no playing copy is at stake: the
// group is offered and saved as before.
void stillOffered(const fs::path &scratch, bool filesThere)
{
    const std::string what = filesThere ? "a group with every file there" : "a group with every file missing";
    const fs::path stick = fs::canonical(scratch) / (filesThere ? "STICK-all" : "STICK-none");
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", filesThere ? "kept.mp3" : ""});
    if (!filesThere) {
        fs::remove(stick / "Contents" / "spellings" / "other copy.mp3");
    }
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (controller.plansModel()->plans().size() != 1 || controller.groupsLeftOut() != 0) {
        fail(what + ": " + std::to_string(controller.plansModel()->plans().size()) + " groups offered, "
             + controller.audioComparisonNote().toStdString());
    }
    controller.search(QStringLiteral("nothing is called this"));
    if (controller.plansModel()->rowCount() != 0 || controller.groupsOffered() != 1) {
        fail(what + ": a search changed the number of groups offered to "
             + std::to_string(controller.groupsOffered()));
    }
    controller.search(QString());
    controller.setAllIncluded(true);
    controller.apply();
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    if (!summary.value(QStringLiteral("error")).toString().isEmpty() || spelledRows(stick).size() != 1) {
        fail(what + ": the save left " + std::to_string(spelledRows(stick).size()) + " rows, "
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    std::cout << what << " is offered and saved OK, listed for deletion:";
    for (const std::string &path : listed(controller, stick)) {
        std::cout << " " << path;
    }
    std::cout << std::endl;
}

// #424: a pair picked by hand on a stick with OneLibrary is planned with every
// catalog's rows for its files, as a scan plans a group, and saved: not left
// alone as a plan nothing tells OneLibrary's part of.
void handPickedSaved(const fs::path &scratch)
{
    const std::string what = "a hand-picked pair on a stick with OneLibrary";
    const fs::path stick = fs::canonical(scratch) / "STICK-hand";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", "kept.mp3"});
    const fs::path pioneer = stick / "PIONEER";
    if (!seabass::infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pathToUtf8(pioneer))) {
        fail(what + ": the fixture has no OneLibrary");
    }
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    planByHand(controller, stick, what);
    if (controller.plansModel()->plans().size() != 1) {
        fail(what + ": not planned: " + controller.errorMessage().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    if (!summary.value(QStringLiteral("error")).toString().isEmpty() || spelledRows(stick).size() != 1
        || summary.value(QStringLiteral("leftAlone")).toInt() != 0) {
        fail(what + ": the save left " + std::to_string(spelledRows(stick).size()) + " rows and says "
             + summary.value(QStringLiteral("notes")).toString().toStdString() + " "
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    std::cout << what << " is saved OK\n";
}

// The fixture with three groups every catalog lists, and an open session.
LibraryEditSession *stickWithGroups(const fs::path &stick, std::vector<Pair> &pairs)
{
    stickWithOneTrack(stick);
    pairs = addDuplicates(stick);
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    return registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                 pathToQString(pioneer), pathToQString(stick / "Engine Library"));
}

// export.pdb's row ids of a group's two copies.
QStringList rowsTitled(const fs::path &stick, const std::string &title)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    QStringList ids;
    for (const auto &track : seabass::application::ScanLibrary(rekordbox).execute()) {
        if (track.title == title) {
            ids << QString::fromStdString(track.sourceId);
        }
    }
    if (ids.size() != 2) {
        fail("expected two rows titled \"" + title + "\", got " + std::to_string(ids.size()));
    }
    return ids;
}

// #424: a pair picked by hand, then a pair that is refused. The refused pair
// leaves nothing in the list, neither the first pair's plan nor, after the
// first pair was saved, the stick's other groups, so "Merge These Tracks"
// (enabled by a ticked group, on Browse and Library Consistency alike) has
// nothing to stage.
void refusedPairListsNothing(const fs::path &scratch, bool savedFirst)
{
    const std::string what =
        savedFirst ? "a pair refused after a hand-picked pair was saved" : "a pair refused after a hand-picked pair";
    const fs::path stick = fs::canonical(scratch) / (savedFirst ? "STICK-refused-saved" : "STICK-refused");
    std::vector<Pair> pairs;
    LibraryEditSession *session = stickWithGroups(stick, pairs);
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    const QString pioneer = pathToQString(stick / "PIONEER");
    const QStringList first = rowsTitled(stick, pairs[0].title);
    CleanupController controller;
    controller.planManualMerge(QStringLiteral("rekordbox"), pioneer, first[0], first[1]);
    waitIdle(controller);
    if (controller.plansModel()->plans().size() != 1) {
        fail(what + ": the first pair was not planned: " + controller.errorMessage().toStdString());
    }
    // Refused whichever row the save kept: no row has this id.
    const QString kept = first[0];
    if (savedFirst) {
        controller.setAllIncluded(true);
        controller.apply();
        session->save();
        const QVariantMap summary = waitForSave(saved);
        waitIdle(controller);
        if (!summary.value(QStringLiteral("error")).toString().isEmpty()) {
            fail(what + ": the first save: " + summary.value(QStringLiteral("error")).toString().toStdString());
        }
        if (!controller.plansModel()->plans().empty()) {
            fail(what + ": after the save the list holds " + std::to_string(controller.plansModel()->plans().size())
                 + " groups");
        }
    }
    controller.planManualMerge(QStringLiteral("rekordbox"), pioneer, kept, QStringLiteral("999999"));
    waitIdle(controller);
    if (controller.errorMessage().isEmpty() || !controller.plansModel()->plans().empty()
        || controller.includedCount() != 0) {
        fail(what + ": the refused pair lists " + std::to_string(controller.plansModel()->plans().size())
             + " groups, " + std::to_string(controller.includedCount()) + " ticked, and says \""
             + controller.errorMessage().toStdString() + "\"");
    }
    const int pendingBefore = session->pendingCount();
    controller.apply();
    if (session->pendingCount() != pendingBefore) {
        fail(what + ": Merge These Tracks staged " + std::to_string(session->pendingCount() - pendingBefore)
             + " changes");
    }
    session->discard();
    std::cout << what << " lists nothing OK\n";
}

// #424: the scan and the hand-picked path plan one pair the same: the same
// copy kept, the same rows removed in every catalog, the same cues merged.
void handPickedPlansAsTheScan(const fs::path &scratch)
{
    const std::string what = "a pair picked by hand against the scan";
    const fs::path stick = fs::canonical(scratch) / "STICK-same-plan";
    std::vector<Pair> pairs;
    LibraryEditSession *session = stickWithGroups(stick, pairs);
    const QString pioneer = pathToQString(stick / "PIONEER");
    const auto described = [](const seabass::domain::DuplicateCleanupPlan &plan) {
        std::vector<std::string> removed;
        for (const auto &track : plan.toRemove) {
            removed.push_back(track.format + ":" + track.sourceId + ":" + track.filePath);
        }
        std::sort(removed.begin(), removed.end());
        std::vector<std::string> cues;
        for (const auto &cue : plan.mergedCuesForSurvivor) {
            cues.push_back(std::to_string(cue.hotCueNumber) + "@" + std::to_string(std::llround(cue.positionMs)));
        }
        std::sort(cues.begin(), cues.end());
        std::string text = "kept " + plan.survivor.format + ":" + plan.survivor.sourceId + ":" + plan.survivor.filePath
            + "; removed";
        for (const auto &item : removed) {
            text += " " + item;
        }
        text += "; cues";
        for (const auto &item : cues) {
            text += " " + item;
        }
        text += "; left out " + std::to_string(plan.cuesLeftOut);
        return text;
    };
    CleanupController scanned;
    scanned.scan(QStringLiteral("rekordbox"), pioneer);
    waitIdle(scanned);
    std::map<std::string, std::string> byTitle;
    for (const auto &plan : scanned.plansModel()->plans()) {
        byTitle[plan.survivor.title] = described(plan);
    }
    if (byTitle.size() != pairs.size()) {
        fail(what + ": the scan planned " + std::to_string(byTitle.size()) + " groups");
    }
    for (const Pair &pair : pairs) {
        for (const bool reversed : {false, true}) {
            const QStringList ids = rowsTitled(stick, pair.title);
            CleanupController byHand;
            byHand.planManualMerge(QStringLiteral("rekordbox"), pioneer, ids[reversed ? 1 : 0], ids[reversed ? 0 : 1]);
            waitIdle(byHand);
            if (byHand.plansModel()->plans().size() != 1) {
                fail(what + ": not planned by hand: " + byHand.errorMessage().toStdString());
            }
            const std::string hand = described(byHand.plansModel()->plans().front());
            if (hand != byTitle[pair.title]) {
                fail(what + ": the scan plans \"" + byTitle[pair.title] + "\", by hand \"" + hand + "\"");
            }
        }
    }
    (void)session;
    std::cout << what << " is the same plan OK\n";
}

// #424: with Engine's library unreadable the scan cannot fold the rows into
// files, and a save of such a group leaves it alone. The page says so before
// anything is staged, naming Engine, and ticks none of those groups; a pair
// picked by hand is refused for it.
void unreadLibraryNamedBeforeStaging(const fs::path &scratch)
{
    const std::string what = "groups not compared for an unreadable Engine library";
    const fs::path stick = fs::canonical(scratch) / "STICK-engine-unread";
    stickWithOneTrack(stick);
    const std::vector<Pair> pairs = addDuplicates(stick);
    const fs::path database = stick / "Engine Library" / "Database2" / "m.db";
    for (const char *side : {"-wal", "-shm", "-journal"}) {
        fs::remove(fs::path(pathToUtf8(database) + side));
    }
    {
        std::ofstream junk(database, std::ios::binary | std::ios::trunc);
        junk << std::string(8192, 'x');
    }
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session =
        registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                              pathToQString(pioneer), pathToQString(stick / "Engine Library"));

    CleanupController scanned;
    scanned.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(scanned);
    const std::string note = scanned.audioComparisonNote().toStdString();
    // The unfolded rows group two of the three pairs here, and the count is
    // not this test's point: none of the groups offered may be ticked.
    if (scanned.plansModel()->plans().empty() || scanned.includedCount() != 0
        || note.find("The Engine DJ library on this stick could not be read") == std::string::npos
        || note.find("not ticked") == std::string::npos) {
        fail(what + ": the scan offers " + std::to_string(scanned.plansModel()->plans().size()) + " groups, "
             + std::to_string(scanned.includedCount()) + " ticked, and says \"" + note + "\"");
    }

    const QStringList ids = rowsTitled(stick, pairs[0].title);
    CleanupController byHand;
    byHand.planManualMerge(QStringLiteral("rekordbox"), pathToQString(pioneer), ids[0], ids[1]);
    waitIdle(byHand);
    const std::string refusal = byHand.errorMessage().toStdString();
    if (!byHand.plansModel()->plans().empty() || byHand.includedCount() != 0
        || refusal.find("The Engine DJ library on this stick could not be read") == std::string::npos) {
        fail(what + ": by hand it lists " + std::to_string(byHand.plansModel()->plans().size())
             + " groups and says \"" + refusal + "\"");
    }
    std::cout << what << " is said before staging OK\n";

    // Ticked anyway and saved, the group is left alone, and the save names
    // the library that could not be read: Engine's, not OneLibrary's.
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    scanned.setIncluded(0, true);
    scanned.apply();
    if (session->pendingCount() < 1) {
        fail(what + ": the ticked group was not staged: " + scanned.errorMessage().toStdString());
    }
    session->save();
    const QVariantMap summary = waitForSave(saved);
    const std::string notes = summary.value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  saved anyway: \"" << notes << "\"\n";
    if (notes.find("rating and comment in Engine DJ could not be read") == std::string::npos
        || notes.find("in OneLibrary") != std::string::npos) {
        fail(what + ": the save does not name Engine DJ: \"" + notes + "\" "
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    std::cout << what << " is named by the save that leaves the group alone OK\n";
}

// A library the scan could not read, with nothing to group: the page names
// it and says copies may be missing, not that none were found, and so for
// the files no library lists, whose search it refused. `format` is the
// library made unreadable: "rekordbox" (export.pdb), "onelibrary"
// (exportLibrary.db) or "engine" (m.db); the page reads another one.
void unreadLibraryMayHideCopies(const fs::path &scratch, const std::string &format)
{
    const std::string what = "a scan without the " + format + " library";
    const fs::path stick = fs::canonical(scratch) / ("STICK-unread-" + format);
    stickWithOneTrack(stick);
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engineDir = stick / "Engine Library";
    const fs::path database = format == "rekordbox" ? pioneer / "rekordbox" / "export.pdb"
        : format == "onelibrary"
            ? pathFromUtf8(seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)))
            : engineDir / "Database2" / "m.db";
    for (const char *side : {"-wal", "-shm", "-journal"}) {
        fs::remove(fs::path(pathToUtf8(database) + side));
    }
    {
        std::ofstream junk(database, std::ios::binary | std::ios::trunc);
        junk << std::string(8192, 'x');
    }
    const std::string named = format == "rekordbox" ? "The DeviceLibrary library on this stick could not be read"
        : format == "onelibrary"                    ? "The OneLibrary library on this stick could not be read"
                                                    : "The Engine DJ library on this stick could not be read";
    CleanupController scanned;
    if (format == "rekordbox") {
        scanned.scan(QStringLiteral("engine"), pathToQString(engineDir));
    } else {
        scanned.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    }
    waitIdle(scanned);
    const std::string note = scanned.audioComparisonNote().toStdString();
    const std::string unread = scanned.librariesUnread().toStdString();
    const QString refusal = scanned.unreferencedFiles().value(QStringLiteral("refusal")).toString();
    std::cout << "  " << what << ": " << scanned.plansModel()->plans().size() << " groups, note \"" << note << "\"\n";
    if (!scanned.errorMessage().isEmpty() || !scanned.plansModel()->plans().empty()) {
        fail(what + ": expected an empty list and no error, got " + std::to_string(scanned.plansModel()->plans().size())
             + " groups and \"" + scanned.errorMessage().toStdString() + "\"");
    }
    if (unread != named || note.find(named + ", so some duplicate copies may be missing from this list") != 0) {
        fail(what + ": the library is not named first, \"" + unread + "\", note \"" + note + "\"");
    }
    const std::string library = named.substr(4, named.find(" library") - 4);
    if (refusal.toStdString().find("The " + library + " library on this stick could not be read") != 0
        || note.find("files no library lists were not looked for") == std::string::npos) {
        fail(what + ": the refused search for files no library lists is not said: \"" + refusal.toStdString()
             + "\", note \"" + note + "\"");
    }
    std::cout << what << " names the library and says copies may be missing OK\n";
}

void addCopyToPlus(const fs::path &stick, const seabass::domain::Track &original,
                   const std::string &folderName = "spellings", const std::string &title = "Spelled track")
{
    namespace infra = seabass::infrastructure;
    infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(stick / "PIONEER"));
    infra::onelibrary::OneLibraryCueWriter::NewTrack plus;
    plus.filePath = pathToUtf8(stick / "Contents" / folderName / "other copy.mp3");
    plus.title = title;
    plus.artist = original.artist;
    plus.lengthSeconds = static_cast<int>(original.durationSeconds);
    plus.fileSizeBytes = 3000000;
    plus.date = "2026-12-24";
    oneLibrary.addTrack(plus);
}

// #439: Device Library Plus lists the other copy, and of the kept one only a
// row whose file is gone. Picked by hand, the save must not send the
// playlists to that row. The dead row names another file name, not another
// letter case of the kept one, so this runs on every disk (#444); the
// spellings that only a case-sensitive disk keeps apart are
// onelibrary_cue_writer_test's case #444.
void deadKeptRowInPlusRefused(const fs::path &scratch)
{
    namespace infra = seabass::infrastructure;
    const std::string what = "a hand-picked pair whose kept copy has only a dead row in Device Library Plus";
    const fs::path stick = fs::canonical(scratch) / "STICK-dead-kept";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    const fs::path folder = stick / "Contents" / "spellings";
    plantKeptAndCopy(stick, original, {"kept.mp3", "kept gone.mp3", "kept.mp3"});
    if (fs::exists(folder / "kept gone.mp3")) {
        fail(what + ": the dead row's file is there");
    }
    addCopyToPlus(stick, original);
    const fs::path pioneer = stick / "PIONEER";
    const fs::path copy = folder / "other copy.mp3";
    // Planned with every catalog's rows for its files (#424), the pair is
    // one a scan holds back (#434), for its spelling or for the library it
    // would leave: not offered, and nothing changes.
    CleanupController controller;
    const std::string before = catalogsNaming(stick, copy);
    planByHand(controller, stick, what);
    const std::string error = controller.errorMessage().toStdString();
    if (!controller.plansModel()->plans().empty() || catalogsNaming(stick, copy) != before
        || spelledRows(stick).size() != 2 || listed(controller, stick).count("Contents/spellings/other copy.mp3") != 0
        || error.find("left as they are") == std::string::npos) {
        fail(what + ": the other copy was named by \"" + before + "\", now \"" + catalogsNaming(stick, copy)
             + "\"; the page says " + error);
    }
    std::cout << what << " is not offered (" << error << ") and nothing changes OK\n";

    // Library Health's repair takes the same look, by row id.
    infra::onelibrary::OneLibraryCueWriter oneLibrary(pathToUtf8(pioneer));
    bool refused = false;
    for (const auto &[id, path] : oneLibrary.contentPaths()) {
        if (path.find("other copy") != std::string::npos) {
            try {
                oneLibrary.removeTrackByIdReplacingWithFile(id, pathToUtf8(folder / "kept.mp3"));
            } catch (const infra::onelibrary::OneLibrarySurvivorMissing &) {
                refused = true;
            }
        }
    }
    if (!refused) {
        fail(what + ": removed by id onto the dead row");
    }
    std::cout << what << " is refused by id too OK\n";
}

// #434: the other copy is in Device Library Plus and the copy that would be
// kept is not: removing it would take the song out of that library. The group
// is not offered, and the page says so.
void strandingGroupIsTold(const fs::path &scratch)
{
    namespace infra = seabass::infrastructure;
    const fs::path stick = fs::canonical(scratch) / "STICK-stranding";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", "kept.mp3"});
    addCopyToPlus(stick, original);
    expectHeld(stick, "a group that would leave a library without the song",
               "out of the OneLibrary library on this stick, as the file that would be kept, "
               "Contents/spellings/kept.mp3, is not in that library. Add that file there in rekordbox");
}

// #434: the kept copy's file goes after the group was staged: the save looks
// again and leaves the group.
void keptFileGoneBeforeSave(const fs::path &scratch, bool byHand)
{
    const std::string what = byHand ? "a hand-picked pair whose kept file goes before the save"
                                    : "a group whose kept file goes before the save";
    const fs::path stick = fs::canonical(scratch) / (byHand ? "STICK-gone-hand" : "STICK-gone");
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", "kept.mp3"});
    const fs::path pioneer = stick / "PIONEER";
    const fs::path copy = stick / "Contents" / "spellings" / "other copy.mp3";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    if (byHand) {
        planByHand(controller, stick, what);
    } else {
        controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
        waitIdle(controller);
    }
    if (controller.plansModel()->plans().size() != 1) {
        fail(what + ": expected the group to be offered first, " + controller.errorMessage().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    const std::string before = catalogsNaming(stick, copy);
    fs::remove(stick / "Contents" / "spellings" / "kept.mp3");
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    if (catalogsNaming(stick, copy) != before || spelledRows(stick).size() != 2
        || listed(controller, stick).count("Contents/spellings/other copy.mp3") != 0) {
        fail(what + ": the save changed the group: the other copy was named by \"" + before + "\", now \""
             + catalogsNaming(stick, copy) + "\"");
    }
    const std::string notes = summary.value(QStringLiteral("notes")).toString().toStdString();
    if (!summary.value(QStringLiteral("error")).toString().isEmpty()
        || notes.find("\"Spelled track\" was left as it was") == std::string::npos
        || notes.find("is not on the stick") == std::string::npos
        || summary.value(QStringLiteral("skipped")).toInt() < 1
        || summary.value(QStringLiteral("leftAloneNoted")) != summary.value(QStringLiteral("leftAlone"))) {
        fail(what + ": the save says " + notes + " "
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    std::cout << what << " is left alone and the save says so OK\n";
}

// #438: every file the libraries on the stick name is planted, so that a
// missing file is one of a few, not most of the library. Small ones: they
// hold no length to find, and each scan searches all of every file for it.
void plantEveryListedFile(const fs::path &stick)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    seabass::infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick / "Engine Library"));
    for (seabass::application::LibraryReader *reader :
         std::initializer_list<seabass::application::LibraryReader *>{&rekordbox, &engine}) {
        for (const auto &track : seabass::application::ScanLibrary(*reader).execute()) {
            const fs::path file = pathFromUtf8(track.filePath);
            if (!track.filePath.empty() && !fs::exists(file)) {
                fs::create_directories(file.parent_path());
                plant(file, 1000);
            }
        }
    }
}

// The export.pdb row id of the planted copy named `fileName`.
uint32_t spelledRowOf(const fs::path &stick, const std::string &fileName)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    for (const auto &track : seabass::application::ScanLibrary(rekordbox).execute()) {
        if (track.title == "Spelled track" && pathFromUtf8(track.filePath).filename() == fileName) {
            return static_cast<uint32_t>(std::stoul(track.sourceId));
        }
    }
    fail("no row for " + fileName);
}

// The playlists the planted copy named `fileName` is in.
std::vector<std::string> playlistsOf(const fs::path &stick, const std::string &fileName)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
    std::vector<std::string> names;
    for (const auto &track : seabass::application::ScanLibrary(rekordbox).execute()) {
        if (track.title == "Spelled track" && pathFromUtf8(track.filePath).filename() == fileName) {
            for (const auto &membership : track.playlists) {
                names.push_back(membership.name);
            }
        }
    }
    return names;
}

// #438: the copy the libraries rate best, kept.mp3, has no file; the other copy
// plays. It is kept instead, in a playlist of its own place.
fs::path stickWithMissingKeptFile(const fs::path &scratch, const std::string &name)
{
    const fs::path stick = fs::canonical(scratch) / name;
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", ""});
    plantEveryListedFile(stick);
    fs::remove(stick / "Contents" / "spellings" / "kept.mp3");
    seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick / "PIONEER" / "rekordbox" / "export.pdb"));
    const uint32_t list = pdb.createPlaylist(0, "Missing kept", false);
    if (list == 0 || pdb.appendPlaylistEntries(list, {spelledRowOf(stick, "kept.mp3")}) != 1 || !pdb.commit()) {
        fail(name + ": the playlist was not written");
    }
    return stick;
}

void missingKeptFileKeepsTheOther(const fs::path &scratch, bool byHand)
{
    const std::string what = byHand ? "a hand-picked pair whose better copy has no file"
                                    : "a group whose better copy has no file";
    const fs::path stick = stickWithMissingKeptFile(scratch, byHand ? "STICK-around-hand" : "STICK-around");
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    if (byHand) {
        planByHand(controller, stick, what);
    } else {
        controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
        waitIdle(controller);
    }
    const auto &plans = controller.plansModel()->plans();
    if (plans.size() != 1 || controller.groupsLeftOut() != 0) {
        fail(what + ": " + std::to_string(plans.size()) + " groups offered, " + controller.errorMessage().toStdString()
             + " " + controller.audioComparisonNote().toStdString());
    }
    const QModelIndex row = controller.plansModel()->index(0);
    const QString reason = controller.plansModel()->data(row, CleanupPlanListModel::SurvivorReasonRole).toString();
    if (pathFromUtf8(plans[0].survivor.filePath).filename() != "other copy.mp3" || plans[0].missingFiles.size() != 1
        || !reason.startsWith(QStringLiteral("Keeps the copy that plays"))) {
        fail(what + ": keeps " + plans[0].survivor.filePath + ", says \"" + reason.toStdString() + "\"");
    }
    if (!byHand && controller.plansModel()->data(row, CleanupPlanListModel::IncludedRole).toBool()) {
        fail(what + ": ticked by itself");
    }
    controller.setAllIncluded(true);
    controller.apply();
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    const QStringList rows = spelledRows(stick);
    if (!summary.value(QStringLiteral("error")).toString().isEmpty() || rows.size() != 1
        || rows[0].toUInt() != spelledRowOf(stick, "other copy.mp3")) {
        fail(what + ": the save left " + std::to_string(rows.size()) + " rows, "
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    const auto lists = playlistsOf(stick, "other copy.mp3");
    if (std::find(lists.begin(), lists.end(), "Missing kept") == lists.end()) {
        fail(what + ": the copy kept is not in the missing copy's playlist");
    }
    const std::set<std::string> deleting = listed(controller, stick);
    if (!deleting.empty()) {
        fail(what + ": listed for deletion: " + text(deleting));
    }
    if (!fs::exists(stick / "Contents" / "spellings" / "other copy.mp3")) {
        fail(what + ": the copy kept is gone");
    }
    std::cout << what << " keeps the copy that plays, in its playlist, listing nothing for deletion OK\n";
}

// #438: the missing file is back before the save: the group was chosen for
// another stick, and the save leaves it alone.
void missingFileBackBeforeSave(const fs::path &scratch)
{
    const std::string what = "a group whose missing file is back before the save";
    const fs::path stick = stickWithMissingKeptFile(scratch, "STICK-around-back");
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    if (controller.plansModel()->plans().size() != 1) {
        fail(what + ": expected the group offered first, " + controller.audioComparisonNote().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    plant(stick / "Contents" / "spellings" / "kept.mp3", 4000000);
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    const std::string notes = summary.value(QStringLiteral("notes")).toString().toStdString();
    if (spelledRows(stick).size() != 2 || notes.find("is on the stick again") == std::string::npos
        || summary.value(QStringLiteral("leftAloneNoted")) != summary.value(QStringLiteral("leftAlone"))) {
        fail(what + ": " + std::to_string(spelledRows(stick).size()) + " rows, the save says " + notes);
    }
    std::cout << what << " is left alone and the save says so OK\n";
}

// #438: held instead, where the missing file looks like one of many, or a
// library is unread so the missing copy's entry there could stay behind.
void missingKeptFileHeld(const fs::path &scratch, const std::string &how)
{
    const std::string what = "a missing kept file with " + how;
    const fs::path stick = stickWithMissingKeptFile(scratch, "STICK-around-" + how.substr(0, how.find(' ')));
    std::string said;
    if (how == "most of the library gone") {
        seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick / "PIONEER"));
        seabass::infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick / "Engine Library"));
        for (seabass::application::LibraryReader *reader :
             std::initializer_list<seabass::application::LibraryReader *>{&rekordbox, &engine}) {
            for (const auto &track : seabass::application::ScanLibrary(*reader).execute()) {
                if (pathFromUtf8(track.filePath).filename() != "other copy.mp3") {
                    fs::remove(pathFromUtf8(track.filePath));
                }
            }
        }
        said = "or at least half of the library";
    } else {
        const fs::path database = stick / "Engine Library" / "Database2" / "m.db";
        for (const char *side : {"-wal", "-shm", "-journal"}) {
            fs::remove(fs::path(pathToUtf8(database) + side));
        }
        std::ofstream junk(database, std::ios::binary | std::ios::trunc);
        junk << std::string(8192, 'x');
        said = "a library on the stick could not be read, so that copy's entry";
    }
    expectHeld(stick, what, said);
}

// #438: which missing files look like more than a deleted song, looked at on
// the disk.
void missingFilesWideAsked(const fs::path &scratch)
{
    const fs::path root = fs::canonical(scratch) / "wide";
    fs::create_directories(root / "ok");
    fs::create_directories(root / "two");
    fs::create_directories(root / "one");
    const auto listed = [](const fs::path &file) {
        seabass::domain::Track t;
        t.filePath = pathToUtf8(file);
        return t;
    };
    std::vector<seabass::domain::Track> library;
    for (int i = 0; i < 6; ++i) {
        const fs::path file = root / "ok" / ("f" + std::to_string(i) + ".mp3");
        plant(file, 1000);
        library.push_back(listed(file));
    }
    library.push_back(listed(root / "ok" / "gone.mp3"));
    library.push_back(listed(root / "two" / "t1.mp3"));
    library.push_back(listed(root / "two" / "t2.mp3"));
    library.push_back(listed(root / "one" / "o1.mp3"));
    library.push_back(listed(root / "nofolder" / "x.mp3"));
    seabass::domain::Track stray = listed(root / "two" / "stray.mp3");
    stray.isUnreferenced = true;
    plant(root / "two" / "stray.mp3", 1000);
    library.push_back(stray);
    MissingFilesWide wide(library);
    const auto expect = [&](MissingFilesWide &asked, const fs::path &file, bool expected, const std::string &why) {
        if (asked.looksWide(pathToUtf8(file)) != expected) {
            fail("MissingFilesWide: " + why);
        }
    };
    expect(wide, root / "ok" / "gone.mp3", false, "one gone beside files that are there");
    expect(wide, root / "one" / "o1.mp3", false, "the one song of a folder that is there");
    expect(wide, root / "two" / "t1.mp3", true, "every listed file of a folder gone, a stray beside them");
    expect(wide, root / "nofolder" / "x.mp3", true, "a folder that is not there");
    // Most of the library gone: 10 of its 11 listed files.
    for (int i = 0; i < 6; ++i) {
        fs::remove(root / "ok" / ("f" + std::to_string(i) + ".mp3"));
    }
    plant(root / "ok" / "f0.mp3", 1000);
    MissingFilesWide most(library);
    expect(most, root / "ok" / "gone.mp3", true, "most of the library gone");
    std::cout << "which missing files look like many OK\n";
}

// #438 M2: of three copies, two have no file; the first of them was deleted
// beside files that are there, the second one's folder is not there at all.
// Each missing file is asked, so the group is held, naming the second.
void everyMissingFileAskedWide(const fs::path &scratch)
{
    const fs::path root = fs::canonical(scratch) / "wide-every";
    fs::create_directories(root / "ok");
    const auto copy = [](const fs::path &file, const std::string &id, int bitrate) {
        seabass::domain::Track t;
        t.sourceId = id;
        t.format = "rekordbox";
        t.filePath = pathToUtf8(file);
        t.filename = pathToUtf8(file.filename());
        t.durationSeconds = 200.0;
        t.bitrate = bitrate;
        t.fileSizeBytes = 8'000'000;
        return t;
    };
    std::vector<seabass::domain::Track> library;
    for (int i = 0; i < 6; ++i) {
        const fs::path file = root / "ok" / ("f" + std::to_string(i) + ".mp3");
        plant(file, 1000);
        library.push_back(copy(file, "f" + std::to_string(i), 128));
    }
    plant(root / "ok" / "plays.mp3", 1000);
    seabass::domain::DuplicateGroup group;
    group.tracks = {copy(root / "ok" / "deleted.mp3", "deleted", 320),
                    copy(root / "folder not there" / "gone.mp3", "gone", 256),
                    copy(root / "ok" / "plays.mp3", "plays", 128)};
    for (const auto &track : group.tracks) {
        library.push_back(track);
    }
    MissingFilesWide wide(library);
    const PlannedAroundMissing around = planAroundMissingFiles(group, wide, true);
    if (around.answer != AroundMissing::LooksWide || around.namedFile != group.tracks[1].filePath
        || around.plan.missingFiles.size() != 2) {
        fail("of two missing files, the second one's folder gone: answer "
             + std::to_string(static_cast<int>(around.answer)) + ", named " + around.namedFile);
    }
    const QString said = aroundMissingHeldText(around.answer, QStringLiteral("deleted.mp3"), QStringLiteral("gone.mp3"));
    if (!said.contains(QStringLiteral("kept, deleted.mp3, is not on the stick. Nor is gone.mp3"))) {
        fail("the held sentence names the two files: " + said.toStdString());
    }
    std::cout << "every missing file is asked whether it looks like many OK\n";
}

// #438 S4: of three copies, two have no file. The cues the copy that plays
// lacks are on the second of them, not on the one that would be kept, and
// in Engine only: rekordbox's entries of the two are alike. The held
// sentence names that copy and that library, not the kept one's entry.
void cuesOnTheOtherMissingCopy(const fs::path &scratch)
{
    const fs::path root = fs::canonical(scratch) / "cues-other-missing";
    fs::create_directories(root / "ok");
    const seabass::domain::CuePoint hot1{seabass::domain::CuePoint::Kind::Hot, 1, 30000.0, "", "drop"};
    const auto row = [](const std::string &format, const std::string &id, std::vector<seabass::domain::CuePoint> cues) {
        seabass::domain::CatalogRowRef r;
        r.format = format;
        r.sourceId = id;
        r.cues = std::move(cues);
        return r;
    };
    const auto copy = [](const fs::path &file, const std::string &id, int bitrate,
                         std::vector<seabass::domain::CatalogRowRef> rows) {
        seabass::domain::Track t;
        t.sourceId = id;
        t.format = "rekordbox";
        t.filePath = pathToUtf8(file);
        t.filename = pathToUtf8(file.filename());
        t.durationSeconds = 200.0;
        t.bitrate = bitrate;
        t.fileSizeBytes = 8'000'000;
        t.catalogRows = std::move(rows);
        for (const auto &r : t.catalogRows) {
            t.cues = seabass::domain::LocalRestorePlanner::mergeCues(t.cues, r.cues);
        }
        return t;
    };
    std::vector<seabass::domain::Track> library;
    for (int i = 0; i < 6; ++i) {
        const fs::path file = root / "ok" / ("f" + std::to_string(i) + ".mp3");
        plant(file, 1000);
        library.push_back(copy(file, "f" + std::to_string(i), 128, {}));
    }
    plant(root / "ok" / "plays.mp3", 1000);
    seabass::domain::DuplicateGroup group;
    group.tracks = {copy(root / "ok" / "kept.mp3", "kept", 320, {row("rekordbox", "1", {}), row("engine", "11", {})}),
                    copy(root / "ok" / "other.mp3", "other", 256,
                         {row("rekordbox", "2", {hot1}), row("engine", "12", {hot1})}),
                    copy(root / "ok" / "plays.mp3", "plays", 128,
                         {row("rekordbox", "3", {hot1}), row("engine", "13", {})})};
    for (const auto &track : group.tracks) {
        library.push_back(track);
    }
    MissingFilesWide wide(library);
    const PlannedAroundMissing around = planAroundMissingFiles(group, wide, true);
    if (around.answer != AroundMissing::CuesOnMissingCopy || around.namedFile != group.tracks[1].filePath
        || around.library != "engine") {
        fail("the cues on the other missing copy, in Engine only: answer " + std::to_string(static_cast<int>(around.answer))
             + ", named " + around.namedFile + ", library " + around.library);
    }
    const QString said =
        aroundMissingHeldText(around.answer, QStringLiteral("kept.mp3"), QStringLiteral("other.mp3"), around.library);
    if (!said.contains(QStringLiteral("kept, kept.mp3, is not on the stick. Nor is other.mp3, and its entry in Engine "
                                      "DJ has cues the copy that plays lacks."))) {
        fail("the held sentence names the copy with the cues and its library: " + said.toStdString());
    }
    // The kept copy's own entry, and one only the folded cues tell.
    const QString own = aroundMissingHeldText(AroundMissing::CuesOnMissingCopy, QStringLiteral("kept.mp3"), {}, "rekordbox");
    if (!own.contains(QStringLiteral("kept, kept.mp3, is not on the stick, and its entry in DeviceLibrary has cues"))) {
        fail("the kept copy's own entry, by its library: " + own.toStdString());
    }
    const QString folded =
        aroundMissingHeldText(AroundMissing::CuesOnMissingCopy, QStringLiteral("kept.mp3"), QStringLiteral("kept.mp3"), {});
    if (!folded.contains(QStringLiteral("is not on the stick, and its entry has cues"))) {
        fail("no library where none alone tells it: " + folded.toStdString());
    }
    std::cout << "the cues on another missing copy are named by copy and library OK\n";
}

// #438 S3, from the rekordbox and the Engine page: a song and a second copy
// of it, each with rows in all three libraries. Scanned with both files
// there, the copy Clean Up would keep is seen; its file is then taken away.
// Scanned again, the group keeps the other copy, and the save takes the
// missing copy's rows out of every library, deleting nothing.
void missingKeptFileOnPage(const fs::path &scratch, const std::string &format)
{
    const std::string what = "on the " + format + " page, a group whose better copy has no file";
    const fs::path stick = fs::canonical(scratch) / ("STICK-around-page-" + format);
    fs::create_directories(stick);
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs";
    std::error_code ec;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
    if (ec) {
        fail("could not copy the fixture: " + ec.message());
    }
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const std::vector<Pair> pairs = addDuplicates(stick);
    plantEveryListedFile(stick);
    const fs::path pioneer = stick / "PIONEER";
    const QString page = format == "engine" ? pathToQString(stick / "Engine Library") : pathToQString(pioneer);
    const QString pageFormat = QString::fromStdString(format);
    const auto groupOf = [&](CleanupController &controller) -> int {
        const auto &plans = controller.plansModel()->plans();
        for (size_t i = 0; i < plans.size(); ++i) {
            if (plans[i].survivor.title == pairs[0].title) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    CleanupController before;
    before.scan(pageFormat, page);
    waitIdle(before);
    const int chosen = groupOf(before);
    if (chosen < 0 || before.plansModel()->plans()[chosen].toRemove.size() != 1) {
        fail(what + ": the group is not offered with both files there: " + before.audioComparisonNote().toStdString());
    }
    const fs::path keptFile = pathFromUtf8(before.plansModel()->plans()[chosen].survivor.filePath);
    const fs::path otherFile = pathFromUtf8(before.plansModel()->plans()[chosen].toRemove[0].filePath);
    if (catalogsNaming(stick, keptFile) != "roe" || catalogsNaming(stick, otherFile) != "roe") {
        fail(what + ": the copies are not in all three libraries: " + catalogsNaming(stick, keptFile) + ", "
             + catalogsNaming(stick, otherFile));
    }
    fs::remove(keptFile);

    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController after;
    after.scan(pageFormat, page);
    waitIdle(after);
    const int planned = groupOf(after);
    if (planned < 0) {
        fail(what + ": not offered: " + after.audioComparisonNote().toStdString());
    }
    const auto &plan = after.plansModel()->plans()[planned];
    if (pathFromUtf8(plan.survivor.filePath) != otherFile || plan.missingFiles.size() != 1
        || pathFromUtf8(plan.missingFiles[0]) != keptFile) {
        fail(what + ": not planned around it, keeps " + plan.survivor.filePath);
    }
    // This group alone: the other pairs are ticked by themselves.
    after.setAllIncluded(false);
    after.setIncluded(planned, true);
    after.apply();
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(after);
    if (!summary.value(QStringLiteral("error")).toString().isEmpty()) {
        fail(what + ": the save failed: " + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    if (catalogsNaming(stick, keptFile) != "" || catalogsNaming(stick, otherFile) != "roe") {
        fail(what + ": after the save the missing copy is in \"" + catalogsNaming(stick, keptFile)
             + "\", the copy that plays in \"" + catalogsNaming(stick, otherFile) + "\"");
    }
    if (!fs::exists(otherFile)) {
        fail(what + ": the copy that plays is gone");
    }
    const std::set<std::string> deleting = listed(after, stick);
    if (!deleting.empty()) {
        fail(what + ": listed for deletion: " + text(deleting));
    }
    std::cout << what << " keeps the copy that plays, its rows out of all three libraries OK\n";
}

// #425: a group changes on the stick after it was staged, and the save leaves
// it alone. Read again it is listed with what the stick holds now, marked and
// not ticked, and Select All leaves it out until it is ticked on its own.
void changedGroupMarked(const fs::path &scratch)
{
    const std::string what = "a group changed on the stick since it was chosen";
    const fs::path stick = fs::canonical(scratch) / "STICK-marked";
    const seabass::domain::Track original = stickWithOneTrack(stick);
    plantKeptAndCopy(stick, original, {"kept.mp3", "", "kept.mp3"});
    const fs::path pioneer = stick / "PIONEER";
    auto *registry = EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(pathToQString(pioneer)), QStringLiteral("STICK"),
                                          pathToQString(pioneer), pathToQString(stick / "Engine Library"));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    auto *model = controller.plansModel();
    if (model->plans().size() != 1 || model->changedSinceChosen(0)) {
        fail(what + ": expected one group, not marked: " + controller.errorMessage().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    if (!seabass::tests::leaveAllStagedAlone(*session)) {
        fail(what + ": nothing was staged, or the stand-in was refused");
    }
    session->save();
    const QVariantMap summary = waitForSave(saved);
    waitIdle(controller);
    if (!summary.value(QStringLiteral("error")).toString().isEmpty() || model->plans().size() != 1) {
        fail(what + ": not listed again after the save: " + controller.errorMessage().toStdString()
             + summary.value(QStringLiteral("error")).toString().toStdString());
    }
    if (!model->changedSinceChosen(0) || model->included(0) || controller.changedSinceChosenCount() != 1) {
        fail(what + ": " + (model->changedSinceChosen(0) ? "marked" : "not marked") + ", "
             + (model->included(0) ? "ticked" : "not ticked"));
    }
    controller.setAllIncluded(true);
    if (model->included(0)) {
        fail(what + ": Select All ticked it");
    }
    // Undo Last Save goes back to just before the save, when the change was
    // there already. Told as an undo tells it: this save wrote nothing.
    emit session->changeApplied(QStringLiteral("undo:last-save"));
    waitIdle(controller);
    if (model->plans().size() != 1 || !model->changedSinceChosen(0) || model->included(0)) {
        fail(what + ": after an undo it is not marked any more, or ticked");
    }
    controller.setIncluded(0, true);
    if (!model->included(0) || model->changedSinceChosen(0) || controller.changedSinceChosenCount() != 0) {
        fail(what + ": ticked on its own, it is not chosen again");
    }
    // A mark stays through a discard, and the group is not ticked under it.
    controller.apply();
    if (session->pendingCount() == 0) {
        fail(what + ": it could not be staged again: " + controller.errorMessage().toStdString());
    }
    model->markChangedSinceChosen(model->markKeysAt(0));
    session->discard();
    if (!model->changedSinceChosen(0) || model->included(0)) {
        fail(what + ": after a discard it is not marked any more, or ticked");
    }
    std::cout << what << " is listed again, marked and not ticked OK\n";
}

// #647: the songs in Engine's playlists do not read. Which copy is in more
// playlists decides between two alike, so no group with a copy in Engine is
// offered, by the scan or by hand, and the page says why.
void enginePlaylistsUnreadHeld(const fs::path &scratch)
{
    namespace infra = seabass::infrastructure;
    const std::string what = "a group whose Engine playlists do not read";
    const fs::path stick = fs::canonical(scratch) / "STICK-playlists-unread";
    stickWithOneTrack(stick);
    const std::vector<Pair> pairs = addDuplicates(stick);
    const QString pioneer = pathToQString(stick / "PIONEER");
    const std::string engine = pathToUtf8(stick / "Engine Library");
    // Every added copy in a playlist only Engine has.
    const std::int64_t list = infra::engine::createEnginePlaylist(engine, std::vector<std::string>{"Only in Engine"});
    int added = 0;
    infra::engine::LibdjinteropEngineReader rows(engine);
    for (const auto &track : seabass::application::ScanLibrary(rows).execute()) {
        if (track.filePath.find("second copy") != std::string::npos) {
            infra::engine::insertIntoEnginePlaylistById(engine, list, std::stoll(track.sourceId), std::nullopt);
            ++added;
        }
    }
    if (added != 3) {
        fail(what + ": expected three added copies in Engine, got " + std::to_string(added));
    }
    const auto scan = [&](const QString &playlist) {
        auto controller = std::make_unique<CleanupController>();
        controller->scan(QStringLiteral("rekordbox"), pioneer, playlist);
        waitIdle(*controller);
        if (!controller->errorMessage().isEmpty()) {
            fail(what + ": the scan: " + controller->errorMessage().toStdString());
        }
        return controller;
    };
    QString first;
    QString second;
    {
        const auto whole = scan({});
        const auto &plans = whole->plansModel()->plans();
        if (plans.size() != pairs.size()) {
            fail(what + ": with the playlists read " + std::to_string(plans.size()) + " groups are offered: "
                 + whole->audioComparisonNote().toStdString());
        }
        first = QString::fromStdString(seabass::domain::rowIdIn(plans.front().survivor, "rekordbox"));
        second = QString::fromStdString(seabass::domain::rowIdIn(plans.front().toRemove.front(), "rekordbox"));
    }

    const fs::path mdb = stick / "Engine Library" / "Database2" / "m.db";
    // A new date, as a library read before is not read again without one.
    const auto touch = [&mdb](int seconds) {
        fs::last_write_time(mdb, fs::last_write_time(mdb) + std::chrono::seconds(seconds));
    };
    seabass::testing::UnreadEnginePlaylists damage(pathToUtf8(mdb));
    touch(10);
    {
        const auto held = scan({});
        const QString note = held->audioComparisonNote();
        if (!held->plansModel()->plans().empty() || held->groupsLeftOut() != static_cast<int>(pairs.size())
            || !note.contains(QStringLiteral("3 groups of copies are not offered"))
            || !note.contains(QStringLiteral("playlists of this stick's Engine Library could not be read"))) {
            fail(what + ": " + std::to_string(held->plansModel()->plans().size()) + " groups offered, "
                 + std::to_string(held->groupsLeftOut()) + " left out: " + note.toStdString());
        }
    }
    CleanupController byHand;
    byHand.planManualMerge(QStringLiteral("rekordbox"), pioneer, first, second);
    waitIdle(byHand);
    if (!byHand.plansModel()->plans().empty()
        || !byHand.errorMessage().contains(QStringLiteral("both were left as they are"))
        || !byHand.errorMessage().contains(QStringLiteral("Engine Library could not be read"))) {
        fail(what + ": picked by hand, " + std::to_string(byHand.plansModel()->plans().size()) + " planned: "
             + byHand.errorMessage().toStdString());
    }
    std::cout << what << ": not offered, nor planned by hand OK\n";
    // Narrowed to the playlist only Engine has, nothing is found to hold: said
    // all the same.
    {
        const auto narrowed = scan(QStringLiteral("Only in Engine"));
        if (!narrowed->plansModel()->plans().empty()
            || !narrowed->audioComparisonNote().contains(QStringLiteral("missing from this list"))) {
            fail(what + ": narrowed to its playlist: " + narrowed->audioComparisonNote().toStdString());
        }
    }
    // Read again with no new date: the unread one was not kept.
    damage.putBack();
    const auto again = scan({});
    if (again->plansModel()->plans().size() != pairs.size()) {
        fail(what + ": the playlists read again, and " + std::to_string(again->plansModel()->plans().size())
             + " groups are offered: " + again->audioComparisonNote().toStdString());
    }
    std::cout << what << ": offered once they read OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "clean_up_then_delete_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    {
        seabass::infrastructure::backup::StickSpace roomy;
        roomy.capacityBytes = std::uint64_t{32} << 30;
        roomy.freeBytes = std::uint64_t{30} << 30;
        roomy.worstCaseBackupBytes = std::uint64_t{64} << 20;
        LibraryEditSession::setStickSpaceMeasureForTesting([roomy](const fs::path &) { return roomy; });
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(roomy);
    }
    // One case alone: "unread <format>", or "unreadsaved" (the save that
    // leaves an unfolded group alone names the library).
    if (argc > 1 && std::string(argv[1]) == "unread" && argc > 2) {
        unreadLibraryMayHideCopies(scratch, argv[2]);
        return EXIT_SUCCESS;
    }
    if (argc > 1 && std::string(argv[1]) == "unreadsaved") {
        unreadLibraryNamedBeforeStaging(scratch);
        return EXIT_SUCCESS;
    }

    // Arrange
    QTemporaryDir stickDir(pathToQString(scratch / "STICK-XXXXXX"));
    if (!stickDir.isValid()) {
        fail("no scratch stick");
    }
    const fs::path stick = fs::canonical(pathFromQString(stickDir.path()));
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engineDir = stick / "Engine Library";
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs";
    std::error_code ec;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
    if (ec) {
        fail("could not copy the fixture: " + ec.message());
    }
    fs::copy(fixture / "engine", engineDir, fs::copy_options::recursive);
    const std::vector<Pair> pairs = addDuplicates(stick);

    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(pathToQString(pioneer));
    if (libraryId.isEmpty()) {
        fail("the scratch stick has no library id");
    }
    auto *session = registry->openSession(libraryId, QStringLiteral("STICK"), pathToQString(pioneer),
                                          pathToQString(engineDir));
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    const std::set<std::string> before = filesOn(stick);

    // #427: a row whose path could not be read is never offered as a copy to
    // remove (nor kept as the one the others go into).
    {
        std::string unreadRow;
        const Pair *held = nullptr;
        seabass::infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(engineDir));
        const auto rows = seabass::application::ScanLibrary(engine).execute();
        for (const auto &pair : pairs) {
            for (const auto &t : rows) {
                std::error_code same;
                // With an artist: that is what still groups a row with no path.
                if (held == nullptr && !t.artist.empty() && fs::equivalent(pathFromUtf8(t.filePath), pair.copy, same)) {
                    unreadRow = t.sourceId;
                    held = &pair;
                }
            }
        }
        if (unreadRow.empty()) {
            fail("no Engine row for the planted copy");
        }
        const fs::path db = engineDir / "Database2" / "m.db";
        int moved = 0;
        const auto touch = [&db, &moved] {
            fs::last_write_time(db, fs::last_write_time(db) + std::chrono::seconds(10 * ++moved));
        };
        CleanupController control;
        control.scan(QStringLiteral("engine"), pathToQString(engineDir));
        waitIdle(control);
        double length = 0;
        for (const auto &plan : control.plansModel()->plans()) {
            if (plan.survivor.title == held->title) {
                length = plan.survivor.durationSeconds;
            }
        }
        if (control.plansModel()->plans().size() != 3 || length <= 0) {
            fail("control: with every path read, expected three groups, got "
                 + std::to_string(control.plansModel()->plans().size()));
        }
        fs::copy_file(db, scratch / "m.db.before");
        // A row with no path groups by title, artist and length alone, and
        // its Engine row has no length (the other catalogs' rows did).
        {
            sqlite3 *raw = nullptr;
            char *sql = sqlite3_mprintf("UPDATE Track SET length = %d WHERE id = %Q;", static_cast<int>(length),
                                        unreadRow.c_str());
            if (sqlite3_open(pathToUtf8(db).c_str(), &raw) != SQLITE_OK
                || sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) != SQLITE_OK || sqlite3_changes(raw) != 1) {
                fail("could not give the row a length");
            }
            sqlite3_free(sql);
            sqlite3_close(raw);
        }
        seabass::infrastructure::pathUnreadableForTesting = [&unreadRow](std::string_view format, std::string_view id) {
            return format == "engine" && id == unreadRow;
        };
        touch();
        CleanupController engineSide;
        engineSide.scan(QStringLiteral("engine"), pathToQString(engineDir));
        waitIdle(engineSide);
        for (const auto &plan : engineSide.plansModel()->plans()) {
            for (const auto &track : plan.group.tracks) {
                if (track.pathUnread) {
                    fail("a group with an unreadable path is offered: " + track.title);
                }
            }
        }
        if (engineSide.plansModel()->plans().size() != 2) {
            fail("expected the other two groups, got " + std::to_string(engineSide.plansModel()->plans().size()) + "; "
                 + engineSide.errorMessage().toStdString());
        }
        const QString note = engineSide.audioComparisonNote();
        if (!note.contains(QString::fromStdString(held->title)) || !note.contains("could not be read")
            || !note.contains("add it again in Engine DJ Desktop")) {
            fail("the held back group is not said: " + note.toStdString());
        }
        seabass::infrastructure::pathUnreadableForTesting = nullptr;
        fs::copy_file(scratch / "m.db.before", db, fs::copy_options::overwrite_existing);
        touch();
    }

    CleanupController controller;
    controller.scan(QStringLiteral("rekordbox"), pathToQString(pioneer));
    waitIdle(controller);
    const auto &plans = controller.plansModel()->plans();
    if (plans.size() != 3) {
        fail("Clean Up found " + std::to_string(plans.size()) + " group(s), expected the three planted; "
             + controller.errorMessage().toStdString());
    }

    // Tick two of the three groups; what each removes is the plan's choice
    // of copy, so it is read off the plan.
    controller.setAllIncluded(false);
    std::set<std::string> doomed;
    std::vector<fs::path> kept;
    std::vector<fs::path> untouched;
    int ticked = 0;
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const Pair *pair = nullptr;
        for (const auto &p : pairs) {
            if (p.title == plans[i].survivor.title) {
                pair = &p;
            }
        }
        if (pair == nullptr || plans[i].toRemove.size() != 1) {
            fail("a group is not one of the planted pairs: " + plans[i].survivor.title);
        }
        if (ticked == 2) {
            untouched = {pair->original, pair->copy};
            continue;
        }
        const fs::path removed = pathFromUtf8(plans[i].toRemove.front().filePath);
        const bool removesCopy = fs::equivalent(removed, pair->copy);
        doomed.insert(pathToUtf8((removesCopy ? pair->copy : pair->original).lexically_relative(stick).generic_u8string()));
        kept.push_back(removesCopy ? pair->original : pair->copy);
        controller.setIncluded(static_cast<int>(i), true);
        ++ticked;
    }

    // Act: Clean Up's Save.
    controller.apply();
    if (session->pendingCount() != 2) {
        fail("two groups were ticked and " + std::to_string(session->pendingCount()) + " are staged: "
             + controller.errorMessage().toStdString());
    }
    session->save();
    const QVariantMap cleaned = waitForSave(saved);
    waitIdle(controller);

    // Assert: rows gone from every catalog, files listed and still there.
    if (!cleaned.value("error").toString().isEmpty() || cleaned.value("skipped").toInt() != 0) {
        fail("Clean Up's save: " + cleaned.value("error").toString().toStdString()
             + cleaned.value("notes").toString().toStdString());
    }
    for (const auto &relative : doomed) {
        const std::string left = catalogsNaming(stick, stick / pathFromUtf8(relative));
        if (!left.empty()) {
            fail("still named after Clean Up (" + left + "): " + relative);
        }
    }
    kept.insert(kept.end(), untouched.begin(), untouched.end());
    for (const auto &file : kept) {
        if (catalogsNaming(stick, file) != "roe") {
            fail("a kept file lost a row, named by \"" + catalogsNaming(stick, file) + "\": " + pathToUtf8(file));
        }
    }
    expectSame(listed(controller, stick), doomed, "the files waiting to be deleted");
    for (const auto &relative : doomed) {
        if (!fs::is_regular_file(stick / pathFromUtf8(relative))) {
            fail("Clean Up itself removed a file: " + relative);
        }
    }
    std::cout << "Clean Up's save: two groups' rows gone from all three catalogs, their files listed OK\n";

    // A library the page saw, gone by the time of Save: nothing is deleted.
    {
        const fs::path mdb = engineDir / "Database2" / "m.db";
        const fs::path aside = engineDir / "Database2" / "m.db.aside";
        if (!controller.setAllPendingDeletionIncluded(true)) {
            fail("the listed files could not be ticked: " + controller.errorMessage().toStdString());
        }
        fs::rename(mdb, aside);
        session->save();
        const QVariantMap refused = waitForSave(saved);
        waitIdle(controller);
        fs::rename(aside, mdb);
        const std::string said = refused.value("error").toString().toStdString()
            + refused.value("notes").toString().toStdString();
        for (const auto &relative : doomed) {
            if (!fs::is_regular_file(stick / pathFromUtf8(relative))) {
                fail("deleted with the Engine library gone: " + relative + " " + said);
            }
        }
        if (said.find("Engine DJ") == std::string::npos) {
            fail("the gone library is not named: " + said);
        }
        std::cout << "Delete's save with a library gone since the page loaded: nothing deleted OK\n";
        controller.loadPendingDeletionsOnly(QStringLiteral("rekordbox"), pathToQString(pioneer));
        waitIdle(controller);
    }

    // Act: Delete's Save.
    if (!controller.setAllPendingDeletionIncluded(true)) {
        fail("the listed files could not be ticked: " + controller.errorMessage().toStdString());
    }
    session->save();
    const QVariantMap deleted = waitForSave(saved);
    waitIdle(controller);

    // Assert
    if (!deleted.value("error").toString().isEmpty() || deleted.value("written").toInt() != 2) {
        fail("Delete's save: written " + std::to_string(deleted.value("written").toInt()) + " "
             + deleted.value("error").toString().toStdString() + deleted.value("notes").toString().toStdString());
    }
    std::set<std::string> expected = before;
    for (const auto &relative : doomed) {
        expected.erase(relative);
    }
    expectSame(filesOn(stick), expected, "the files on the stick after the delete");
    expectSame(listed(controller, stick), {}, "the list after the delete");
    std::cout << "Delete's save: exactly the two orphaned files are gone, nothing else OK\n";

    // Act: Undo Last Save.
    session->undoLastSave();
    const QVariantMap undone = waitForSave(saved);
    waitIdle(controller);

    // Assert: a deletion is for good.
    if (!undone.value("error").toString().isEmpty()) {
        fail("the undo: " + undone.value("error").toString().toStdString());
    }
    expectSame(filesOn(stick), expected, "the files on the stick after Undo");
    expectSame(listed(controller, stick), {}, "the list after Undo");
    std::cout << "Undo Last Save: the deleted files stay deleted and unlisted OK\n";

    registry->closeSession(libraryId);

    otherSpellingStays(scratch, false);
    otherSpellingStays(scratch, true);
    unsureSpellingNotOffered(scratch);
    deadRowNotOffered(scratch, true);
    deadRowNotOffered(scratch, false);
    thirdSpellingOffered(scratch);
    missingFilesWideAsked(scratch);
    missingKeptFileKeepsTheOther(scratch, false);
    missingKeptFileKeepsTheOther(scratch, true);
    missingFileBackBeforeSave(scratch);
    everyMissingFileAskedWide(scratch);
    cuesOnTheOtherMissingCopy(scratch);
    missingKeptFileOnPage(scratch, "rekordbox");
    missingKeptFileOnPage(scratch, "engine");
    missingKeptFileHeld(scratch, "most of the library gone");
    missingKeptFileHeld(scratch, "Engine unread");
    keptFileNotOffered(scratch, true);
    for (const bool twins : {false, true}) {
        for (const bool keptOne : {false, true}) {
            nameInDoubtNotOffered(scratch, twins, keptOne);
        }
    }
    scanLeavesTheStickAlone(scratch);
    stillOffered(scratch, true);
    stillOffered(scratch, false);
    keptFileGoneBeforeSave(scratch, false);
    keptFileGoneBeforeSave(scratch, true);
    handPickedSaved(scratch);
    refusedPairListsNothing(scratch, false);
    refusedPairListsNothing(scratch, true);
    handPickedPlansAsTheScan(scratch);
    unreadLibraryNamedBeforeStaging(scratch);
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        unreadLibraryMayHideCopies(scratch, format);
    }
    strandingGroupIsTold(scratch);
    deadKeptRowInPlusRefused(scratch);
    changedGroupMarked(scratch);
    enginePlaylistsUnreadHeld(scratch);
    return EXIT_SUCCESS;
}
