// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Free Up Space deletes a listed file only when every library of the stick
// was read whole. Through CleanupController, each case on a stick of its own
// with a rekordbox, a OneLibrary and an Engine library:
//
// - whole: all read, and the file goes. Every other case keeps it, says
//   which library is why, and leaves it in the list.
// - gone: a library the page saw is not there any more at the delete.
// - no database: it was gone before the page opened, its folder is there.
//   With a file left in it at any depth nothing goes; with only empty
//   folders left, the file goes.
// - unlookable: its database cannot be looked at. A link to itself, which
//   is an error and not "not there".
// - unread path: a row names a file and the path could not be read.
// - an empty path that was read is none of these: the file goes.

#include <QCoreApplication>
#include <QTest>

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

#include "gui/cleanup_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::gui::CleanupController;
using seabass::gui::pathToQString;
using seabass::infrastructure::cleanup::PendingDeletion;
using seabass::infrastructure::cleanup::PendingDeletionManifest;
namespace fs = std::filesystem;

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
    fs::path file;

    PendingDeletionManifest manifest() const
    {
        return PendingDeletionManifest(seabass::pathToUtf8(seabass::infrastructure::paths::stickPendingDeletions(root)));
    }
    fs::path engineDb() const { return root / "Engine Library" / "Database2" / "m.db"; }
    fs::path oneLibraryDb() const { return root / "PIONEER" / "rekordbox" / "exportLibrary.db"; }
};

Stick freshStick(const fs::path &scratch, const fs::path &fixture, const std::string &name)
{
    Stick stick{scratch / name, scratch / name / "Contents" / "left over.mp3"};
    fs::create_directories(stick.file.parent_path());
    fs::copy(fixture / "rekordbox", stick.root / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick.root / "Engine Library", fs::copy_options::recursive);
    std::ofstream(stick.file, std::ios::binary) << "audio";
    PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = seabass::pathToUtf8(stick.file);
    entry.title = "Left Over";
    stick.manifest().append(entry);
    return stick;
}

void waitIdle(CleanupController &controller)
{
    if (!QTest::qWaitFor([&] { return !controller.busy(); }, 60000)) {
        stop("the controller never came to rest");
    }
}

void load(CleanupController &controller, const Stick &stick)
{
    controller.loadPendingDeletionsOnly(QStringLiteral("rekordbox"), pathToQString(stick.root / "PIONEER"));
    waitIdle(controller);
    if (controller.pendingDeletionsModel()->rowCount() != 1) {
        stop("the file is not listed: " + controller.errorMessage().toStdString());
    }
    controller.setAllPendingDeletionIncluded(true);
}

void deleteAll(CleanupController &controller)
{
    controller.deleteSelectedPendingFiles();
    waitIdle(controller);
}

void expectKept(const CleanupController &controller, const Stick &stick, const std::string &what, const QString &library)
{
    const QString said = controller.errorMessage();
    check(fs::exists(stick.file), what + ": the file is kept");
    check(stick.manifest().list().size() == 1, what + ": and stays in the list");
    check(said.contains(QStringLiteral("Nothing was deleted")) && said.contains(library),
          what + ": the page says so and names the library: " + said.toStdString() + controller.statusMessage().toStdString());
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        stop("usage: free_up_space_unread_library_test <one_stick_two_catalogs>");
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = argv[1];
    const fs::path scratch = seabass::testing::scratchRoot() / "free_up_space_unread_library_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    {
        const Stick stick = freshStick(scratch, fixture, "WHOLE");
        CleanupController controller;
        load(controller, stick);
        deleteAll(controller);
        check(!fs::exists(stick.file), "whole: the file is deleted: " + controller.errorMessage().toStdString());
        check(stick.manifest().list().empty(), "whole: and is off the list");
    }
    {
        const Stick stick = freshStick(scratch, fixture, "GONE");
        CleanupController controller;
        load(controller, stick);
        fs::rename(stick.engineDb(), stick.root / "aside");
        deleteAll(controller);
        expectKept(controller, stick, "gone", QStringLiteral("Engine DJ library"));
    }
    // Gone before the page opened, its folder still there: with one file
    // left in it, and with none.
    for (const bool engine : {true, false}) {
        for (const bool leftover : {true, false}) {
            const std::string what = std::string(engine ? "no Engine database" : "no rekordbox database")
                + (leftover ? ", a file left" : ", empty");
            const Stick stick = freshStick(scratch, fixture, std::string(engine ? "BARE-E" : "BARE-R") + (leftover ? "1" : "0"));
            const fs::path folder = engine ? stick.root / "Engine Library" : stick.root / "PIONEER" / "rekordbox";
            fs::remove_all(folder);
            fs::create_directories(folder / "Database2");
            if (leftover) {
                std::ofstream(folder / "Database2" / "left.txt") << "x";
            }
            CleanupController controller;
            load(controller, stick);
            deleteAll(controller);
            if (leftover) {
                expectKept(controller, stick, what,
                           engine ? QStringLiteral("Engine Library") : QStringLiteral("PIONEER/rekordbox"));
                check(controller.errorMessage().contains(QStringLiteral("remove the folder"))
                          && controller.errorMessage().contains(QStringLiteral("Engine Library/Music")) == engine,
                      what + ": the way out: " + controller.errorMessage().toStdString());
            } else {
                check(!fs::exists(stick.file), what + ": the file is deleted: " + controller.errorMessage().toStdString());
            }
        }
    }
    // A stick without the other library's folder, or with one of
    // rekordbox's two databases, is a common one: the file goes.
    {
        const Stick stick = freshStick(scratch, fixture, "ONE");
        fs::remove_all(stick.root / "Engine Library");
        fs::remove(stick.oneLibraryDb());
        CleanupController controller;
        load(controller, stick);
        deleteAll(controller);
        check(!fs::exists(stick.file), "one library: the file is deleted: " + controller.errorMessage().toStdString());
    }
#ifndef _WIN32
    for (const bool engine : {true, false}) {
        const Stick stick = freshStick(scratch, fixture, engine ? "LOOP-E" : "LOOP-O");
        const fs::path db = engine ? stick.engineDb() : stick.oneLibraryDb();
        fs::remove(db);
        fs::create_symlink(db.filename(), db);
        CleanupController controller;
        load(controller, stick);
        deleteAll(controller);
        const std::string what = engine ? "unlookable Engine" : "unlookable OneLibrary";
        expectKept(controller, stick, what, engine ? QStringLiteral("Engine DJ library") : QStringLiteral("OneLibrary library"));
    }
#endif
    for (const std::string format : {"engine", "onelibrary"}) {
        const Stick stick = freshStick(scratch, fixture, "UNREAD-" + format);
        CleanupController controller;
        load(controller, stick);
        int asked = 0;
        seabass::infrastructure::pathUnreadableForTesting = [&](std::string_view of, std::string_view) {
            return of == format && asked++ == 0;
        };
        deleteAll(controller);
        seabass::infrastructure::pathUnreadableForTesting = nullptr;
        check(asked > 0, "unread path in " + format + ": the reader was asked");
        expectKept(controller, stick, "unread path in " + format,
                   format == "engine" ? QStringLiteral("Engine DJ library") : QStringLiteral("OneLibrary library"));
    }
    {
        const Stick stick = freshStick(scratch, fixture, "EMPTY");
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(stick.engineDb()).c_str(), &db) != SQLITE_OK
            || sqlite3_exec(db, "UPDATE Track SET path = '' WHERE id = (SELECT min(id) FROM Track)", nullptr, nullptr,
                            nullptr) != SQLITE_OK
            || sqlite3_changes(db) != 1) {
            stop("could not empty a path");
        }
        sqlite3_close(db);
        CleanupController controller;
        load(controller, stick);
        deleteAll(controller);
        check(!fs::exists(stick.file), "empty path: the file is deleted: " + controller.errorMessage().toStdString());
    }

    // One that cannot be deleted is named, with the reason: that may ask for
    // this very file to be renamed (#478). A folder with a file in it, where
    // the list names a file.
    {
        const Stick stick = freshStick(scratch, fixture, "NAMED");
        fs::remove(stick.file);
        fs::create_directories(stick.file);
        std::ofstream(stick.file / "inside.dat") << "x";
        CleanupController controller;
        load(controller, stick);
        deleteAll(controller);
        const std::string said = controller.statusMessage().toStdString();
        check(fs::exists(stick.file / "inside.dat") && stick.manifest().list().size() == 1, "named: it is kept and stays in the list");
        const std::string wanted = "1 failed to delete: " + seabass::pathToUtf8(stick.file) + ": ";
        check(said.find(wanted) != std::string::npos && said.size() > said.find(wanted) + wanted.size(),
              "named: the page names the file and says why: " + said);
    }

    fs::remove_all(scratch);
    std::cout << failures << " failures" << std::endl;
    return failures == 0 ? 0 : 1;
}
