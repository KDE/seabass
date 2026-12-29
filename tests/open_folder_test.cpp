// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// MediaController::openFolder(): opening an ordinary directory as a
// library, the entry point that makes a restored stick backup (or any
// copy of a library that is not on removable media) reachable from the
// GUI at all.
//
// Runs the real controller, not a fake: openFolder() calls detect(),
// which runs the platform's real RemovableMediaLocator. That is
// deliberate -- whatever sticks happen to be plugged in, the assertions
// below are about the folder rows this test opened, found by path, so a
// machine with sticks and a machine with none both pass.
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>
#include <QStringList>
#include <QStandardPaths>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "hang_limit.hpp"
#include "scratch_path.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/library_access.hpp"
#include "gui/local_file_url.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/read_access.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"

namespace fs = std::filesystem;
using seabass::gui::DetectedStickListModel;
using seabass::gui::MediaController;
using seabass::gui::pathToQString;
using seabass::pathToGenericUtf8;
using seabass::pathToUtf8;

namespace
{

void writeFile(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << "not a real catalog; scanMountedRoot only checks that it exists";
}

// A directory shaped like a mounted stick root: what a restored backup,
// or a copy of a library on an internal disk, actually looks like.
void makeStickShapedFolder(const fs::path &root, bool rekordbox, bool engine)
{
    fs::create_directories(root);
    if (rekordbox) {
        writeFile(root / "PIONEER" / "rekordbox" / "export.pdb");
    }
    if (engine) {
        writeFile(root / "Engine Library" / "Database2" / "m.db");
    }
}

// A path as Windows spells it natively, every separator a backslash:
// what a stored native path looks like there next to the forward-slash
// QString a page holds. normalizedPathKey folds '\\' on every platform,
// so the comparison the controller makes can be exercised here.
std::string windowsSpelling(const std::string &path)
{
    std::string out = path;
    for (size_t i = 1; i < out.size(); ++i) {
        if (out[i] == '/') {
            out[i] = '\\';
        }
    }
    return out;
}

int rowForMountPoint(const DetectedStickListModel &model, const std::string &mountPoint)
{
    for (int row = 0; row < model.rowCount(); ++row) {
        if (model.sticks()[static_cast<size_t>(row)].mountPoint == mountPoint) {
            return row;
        }
    }
    return -1;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    // Never touch the real user's settings: openFolder() persists the
    // opened folder through QSettings, and a test that wrote into
    // ~/.config would change what the actual app shows on next launch.
    const fs::path scratch = seabass::testing::scratchRoot() / "open-folder-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    // Not by naming the application: the controller opens
    // QSettings("seabass", "seabass") exactly as the real app does, and
    // setting organizationName here would hide a regression back to a
    // default-constructed QSettings (which resolves elsewhere, because
    // this app sets no organization or application name at all). The
    // environment variable the platform reads is moved instead -- see
    // sandboxSettings() for why setPath() looked like it did this and
    // did not.
    seabass::testing::sandboxSettings(scratch / "config");
    // The other belt, and the one that carries Windows: there the native
    // store is the registry, which no environment variable redirects, so
    // the format is forced to Ini and given a path. On Linux this pair
    // alone was measured NOT to redirect -- which is how the real config
    // came to hold 232 rows -- so neither belt is dropped for the other.
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       pathToQString(scratch / "config"));

    // And proof, before anything is written: if this ever resolves back
    // to the real store, the assert fires here rather than after the
    // developer's own settings have been appended to.
    //
    // Probed with the same openSeabassSettings() production code
    // actually calls, not a bare QSettings("seabass", "seabass") here:
    // that two-argument constructor is documented to fall back to
    // QSettings::defaultFormat() when no format is given, but on this
    // Qt6/Windows build it does not -- measured directly, its
    // QSettings::format() reads back NativeFormat and fileName()
    // resolves to the registry regardless of setDefaultFormat()/setPath()
    // above. Checking a plain QSettings("seabass","seabass") here would
    // have passed a probe that wasn't checking what MediaController
    // actually opens.
    {
        QSettings probe = seabass::gui::openSeabassSettings();
        const std::string where = probe.fileName().toStdString();
        // generic_string(), not string(): QSettings::fileName() always
        // normalizes to forward slashes (Qt's own convention, like
        // QDir/QFile), regardless of platform, so comparing against
        // fs::path's native (backslash, on Windows) form failed this
        // assert even once the path itself resolved correctly.
        assert(seabass::testing::settingsFileIsSandboxed(where, scratch / "config")
               && "QSettings must resolve inside the test's scratch tree, or SEABASS_HOME's");
    }

    const fs::path both = scratch / "restored-backup";
    const fs::path rbOnly = scratch / "rekordbox-only";
    const fs::path empty = scratch / "just-a-folder";
    makeStickShapedFolder(both, true, true);
    makeStickShapedFolder(rbOnly, true, false);
    fs::create_directories(empty / "holiday photos");

    // A folder carrying both catalogs opens, and lands in the same list
    // and with the same paths every downstream page already expects.
    {
        MediaController controller;
        assert(controller.openFolder(pathToQString(both)).isEmpty());
        const int row = rowForMountPoint(*controller.sticksModel(), pathToUtf8(both));
        assert(row >= 0);
        const auto &stick = controller.sticksModel()->sticks()[static_cast<size_t>(row)];
        assert(stick.isFolder);
        assert(stick.mounted);            // nothing to mount; it is readable now
        assert(stick.devicePath.empty());  // and nothing to eject or format
        assert(stick.rekordboxPath.has_value());
        assert(stick.enginePath.has_value());
        assert(*stick.rekordboxPath == pathToUtf8(both / "PIONEER"));
        assert(*stick.enginePath == pathToUtf8(both / "Engine Library"));
        assert(stick.label == "restored-backup");
        std::cout << "case 1 (folder with both catalogs opens) OK\n";
    }

    // One catalog is enough -- a rekordbox-only export is a normal stick.
    {
        MediaController controller;
        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        const int row = rowForMountPoint(*controller.sticksModel(), pathToUtf8(rbOnly));
        assert(row >= 0);
        const auto &stick = controller.sticksModel()->sticks()[static_cast<size_t>(row)];
        assert(stick.rekordboxPath.has_value());
        assert(!stick.enginePath.has_value());
        std::cout << "case 2 (one catalog is enough) OK\n";
    }

    // A folder with no library is refused, with something a person can
    // act on -- and nothing is added to the list.
    {
        MediaController controller;
        const QString message = controller.openFolder(pathToQString(empty));
        assert(!message.isEmpty());
        assert(message.contains("PIONEER"));  // says which folder to pick instead
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(empty)) < 0);
        std::cout << "case 3 (folder with no library refused) OK\n";
    }

    // A path that does not exist at all is refused, not crashed on.
    {
        MediaController controller;
        assert(!controller.openFolder(QStringLiteral("/nonexistent/nowhere")).isEmpty());
        std::cout << "case 4 (missing path refused) OK\n";
    }

    // Opening the same folder twice leaves one row, not two.
    {
        MediaController controller;
        assert(controller.openFolder(pathToQString(both)).isEmpty());
        assert(controller.openFolder(pathToQString(both)).isEmpty());
        int count = 0;
        for (const auto &stick : controller.sticksModel()->sticks()) {
            count += (stick.mountPoint == pathToUtf8(both)) ? 1 : 0;
        }
        assert(count == 1);
        std::cout << "case 5 (re-opening does not duplicate) OK\n";
    }

    // One folder is remembered, not a list: opening another replaces it,
    // in this session and after a restart. Closing it forgets it.
    {
        {
            MediaController controller;
            assert(controller.openFolder(pathToQString(both)).isEmpty());
            assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
            assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(both)) < 0);
            assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(rbOnly)) >= 0);
        }
        MediaController restarted;
        assert(rowForMountPoint(*restarted.sticksModel(), pathToUtf8(both)) < 0);
        assert(rowForMountPoint(*restarted.sticksModel(), pathToUtf8(rbOnly)) >= 0);

        // ...and closing it drops it, on disk too, without touching the
        // folder itself.
        restarted.closeFolder(pathToQString(rbOnly));
        assert(rowForMountPoint(*restarted.sticksModel(), pathToUtf8(rbOnly)) < 0);
        assert(fs::exists(rbOnly / "PIONEER" / "rekordbox" / "export.pdb"));

        MediaController afterClose;
        assert(rowForMountPoint(*afterClose.sticksModel(), pathToUtf8(rbOnly)) < 0);
        std::cout << "case 6 (one folder remembered across restarts, closable) OK\n";
    }

    // A folder whose library is gone is not listed: a card with nothing in
    // it is clutter. It is still remembered, and comes back with its library.
    {
        const fs::path vanishing = scratch / "goes-away";
        makeStickShapedFolder(vanishing, true, false);
        MediaController controller;
        assert(controller.openFolder(pathToQString(vanishing)).isEmpty());
        fs::rename(vanishing / "PIONEER", scratch / "goes-away-PIONEER");
        controller.detectNow();
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(vanishing)) < 0);
        fs::rename(scratch / "goes-away-PIONEER", vanishing / "PIONEER");
        controller.detectNow();
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(vanishing)) >= 0);
        std::cout << "case 7 (folder without a library is not listed, and returns with it) OK\n";
    }

    // A QML FolderDialog hands over a file:// URL, and that is what the
    // controller receives; it must not be stripped by hand.
    //
    // Built with toLocalFileUrl(), not "file://" + both.string(): that
    // concatenation is exactly the malformed-URL trap that helper's own
    // doc comment warns about -- it happens to produce a valid URL on
    // Linux (an absolute POSIX path already starts with '/', giving the
    // required triple slash) but not on Windows, where both.string() is
    // a backslash path with no leading slash at all
    // ("file://C:\...\restored-backup", missing the slash before the
    // drive letter and never a URL QUrl::toLocalFile() -- what
    // openFolder() actually parses this through -- can resolve). A real
    // QML FolderDialog never hands back a URL shaped like that on any
    // platform; the fixture should not build a test case around one
    // either.
    {
        MediaController controller;
        assert(controller.openFolder(seabass::gui::toLocalFileUrl(pathToUtf8(both))).isEmpty());
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(both)) >= 0);
        std::cout << "case 7b (file:// URL accepted) OK\n";
    }

    // A row opened with an explicit label keeps it across a restart: a
    // browsed backup's directory is a hash, and its label is the stick.
    {
        {
            MediaController controller;
            assert(controller.openFolder(pathToQString(both), "TOURSTICK").isEmpty());
        }
        MediaController restarted;
        const int row = rowForMountPoint(*restarted.sticksModel(), pathToUtf8(both));
        assert(row >= 0);
        assert(restarted.sticksModel()->sticks()[static_cast<size_t>(row)].label == "TOURSTICK");
        assert(restarted.sticksModel()->sticks()[static_cast<size_t>(row)].identity.label == "TOURSTICK");
        std::cout << "case 7c (label survives a restart) OK\n";
    }

    // A folder carrying a marker written for it is flagged read-only on
    // every detect(), from the marker alone -- no archive needed to decide
    // it, and no dependence on where the folder sits.
    {
        const fs::path browsed = scratch / "browsed";
        makeStickShapedFolder(browsed, true, false);
        assert(seabass::infrastructure::local::writeBrowsedBackupMarker(browsed, "/nonexistent/TOURSTICK.zip", browsed));
        MediaController controller;
        assert(controller.openFolder(pathToQString(browsed)).isEmpty());
        int row = rowForMountPoint(*controller.sticksModel(), pathToUtf8(browsed));
        assert(row >= 0);
        assert(controller.sticksModel()->sticks()[static_cast<size_t>(row)].isBrowsedBackup);
        row = rowForMountPoint(*controller.sticksModel(), pathToUtf8(both));
        assert(row < 0 || !controller.sticksModel()->sticks()[static_cast<size_t>(row)].isBrowsedBackup);
        std::cout << "case 7d (marker flags a browsed backup) OK\n";
    }

    // A marker copied from somewhere else names that other directory and
    // is a stray file here: a real stick that was restored from a browse
    // cache must not come up read-only.
    {
        const fs::path stray = scratch / "restored-onto-a-stick";
        makeStickShapedFolder(stray, true, false);
        fs::copy_file(scratch / "browsed" / seabass::infrastructure::local::BrowsedBackupMarkerName,
                      stray / seabass::infrastructure::local::BrowsedBackupMarkerName);
        MediaController controller;
        assert(controller.openFolder(pathToQString(stray)).isEmpty());
        const int row = rowForMountPoint(*controller.sticksModel(), pathToUtf8(stray));
        assert(row >= 0);
        assert(!controller.sticksModel()->sticks()[static_cast<size_t>(row)].isBrowsedBackup);
        std::cout << "case 7e (marker copied from elsewhere is ignored) OK\n";
    }

    // The id a folder gets is stable for a path and different between
    // paths -- it keys the edit lock, so a collision would let two
    // different libraries be edited under one lock.
    {
        assert(MediaController::folderLibraryId("/a/b") == MediaController::folderLibraryId("/a/b"));
        assert(MediaController::folderLibraryId("/a/b") != MediaController::folderLibraryId("/a/c"));
        assert(MediaController::folderLibraryId("/a/b").rfind("folder-", 0) == 0);
        std::cout << "case 8 (folder library id) OK\n";
    }

    // A remembered folder whose directory is gone is not listed, but not
    // forgotten either: a share that is off right now comes back.
    {
        const fs::path share = scratch / "pretend-network-share";
        makeStickShapedFolder(share, true, false);
        {
            MediaController opener;
            assert(opener.openFolder(pathToQString(share)).isEmpty());
        }
        fs::remove_all(share);  // the whole directory, as an unmounted share looks
        {
            MediaController whileAway;
            assert(rowForMountPoint(*whileAway.sticksModel(), pathToUtf8(share)) < 0);
            // openSeabassSettings(), not a bare QSettings("seabass",
            // "seabass"): on Windows the two-argument constructor ignores
            // setDefaultFormat() and would read the real registry.
            QSettings settings = seabass::gui::openSeabassSettings();
            assert(settings.value(QStringLiteral("openedFolders/1/path")).toString().toStdString() == pathToUtf8(share)
                   && "an unreachable folder must be kept, not forgotten");
        }
        makeStickShapedFolder(share, true, false);
        {
            MediaController back;
            assert(rowForMountPoint(*back.sticksModel(), pathToUtf8(share)) >= 0);
        }
        std::cout << "case 9 (unreachable folder is hidden, kept, and returns) OK\n";
    }

    // Going away and coming back are announced as a PAIR.
    //
    // stickRemoved puts StickRemovedDialog on screen; it is NoAutoClose
    // and its "Understood" is live only while the session says the stick
    // is present, which nothing but stickReturned sets back. A folder
    // that announced itself gone and never announced itself back would
    // leave a modal whose only working button discards the user's staged
    // edits -- with the disk already plugged back in.
    {
        const fs::path blips = scratch / "share-that-blips";
        makeStickShapedFolder(blips, true, false);
        MediaController controller;
        assert(controller.openFolder(pathToQString(blips)).isEmpty());

        int removed = 0;
        int returned = 0;
        QObject::connect(&controller, &MediaController::stickRemoved,
                         [&](const QString &, const QString &) { ++removed; });
        QObject::connect(&controller, &MediaController::stickReturned,
                         [&](const QString &, const QString &) { ++returned; });

        // Its catalogs leave the catalog cache with it: whatever comes
        // back at this path is read again, never served from RAM.
        auto &catalogs = seabass::gui::LibraryCatalogCache::instance();
        const std::string blipsPioneer = pathToUtf8(blips / "PIONEER");
        const std::string blipsEngine = pathToUtf8(blips / "Engine Library");
        const auto rekordboxBefore = catalogs.invalidationCount("rekordbox", blipsPioneer);
        const auto oneLibraryBefore = catalogs.invalidationCount("onelibrary", blipsPioneer);
        const auto engineBefore = catalogs.invalidationCount("engine", blipsEngine);
        controller.detectNow();
        assert(catalogs.invalidationCount("rekordbox", blipsPioneer) == rekordboxBefore
               && "a refresh with nothing gone must leave the cache alone");

        fs::remove_all(blips);
        controller.detectNow();
        assert(removed == 1 && returned == 0);
        assert(catalogs.invalidationCount("rekordbox", blipsPioneer) == rekordboxBefore + 1);
        assert(catalogs.invalidationCount("onelibrary", blipsPioneer) == oneLibraryBefore + 1);
        assert(catalogs.invalidationCount("engine", blipsEngine) == engineBefore + 1);
        // Still away: announced once, not once per refresh.
        controller.detectNow();
        controller.detectNow();
        assert(removed == 1);
        assert(catalogs.invalidationCount("rekordbox", blipsPioneer) == rekordboxBefore + 1);

        makeStickShapedFolder(blips, true, false);
        controller.detectNow();
        assert(returned == 1 && "coming back must be announced, or the dialog cannot be dismissed");
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(blips)) >= 0);
        controller.detectNow();
        assert(returned == 1);
        std::cout << "case 10 (going and returning are announced as a pair, and the catalogs are dropped) OK\n";
    }

    // Opening another folder takes the first out of the list the way a
    // pulled stick leaves it: a session still holding it has to hear so.
    {
        const fs::path first = scratch / "first-copy";
        const fs::path second = scratch / "second-copy";
        makeStickShapedFolder(first, true, false);
        makeStickShapedFolder(second, false, true);
        MediaController controller;
        assert(controller.openFolder(pathToQString(first)).isEmpty());
        QStringList removedIds;
        QObject::connect(&controller, &MediaController::stickRemoved,
                         [&](const QString &id, const QString &) { removedIds << id; });
        assert(controller.openFolder(pathToQString(second)).isEmpty());
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(first)) < 0);
        assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(second)) >= 0);
        assert(removedIds == QStringList{QString::fromStdString(MediaController::folderLibraryId(pathToUtf8(first)))});
        std::cout << "case 11 (a replaced folder is announced gone) OK\n";
    }

    // The stick card names every catalog on the stick, OneLibrary among
    // them: its exportLibrary.db sits beside export.pdb.
    {
        const fs::path withOneLibrary = scratch / "with-onelibrary";
        makeStickShapedFolder(withOneLibrary, true, false);
        writeFile(withOneLibrary / "PIONEER" / "rekordbox" / "exportLibrary.db");
        MediaController controller;
        assert(controller.openFolder(pathToQString(withOneLibrary)).isEmpty());
        const auto *model = controller.sticksModel();
        const int row = rowForMountPoint(*model, pathToUtf8(withOneLibrary));
        assert(row >= 0);
        // The file is looked for by the row's reading, off this thread.
        const auto readingsLanded = [model] {
            QElapsedTimer clock;
            clock.start();
            while (model->readingsPending() && clock.elapsed() < seabass::tests::HangLimitMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            }
            return !model->readingsPending();
        };
        assert(readingsLanded());
        assert(model->data(model->index(row), DetectedStickListModel::HasOneLibraryRole).toBool());
        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        const int plain = rowForMountPoint(*model, pathToUtf8(rbOnly));
        assert(plain >= 0);
        assert(readingsLanded());
        assert(!model->data(model->index(plain), DetectedStickListModel::HasOneLibraryRole).toBool());
        std::cout << "case 12 (hasOneLibrary follows exportLibrary.db) OK\n";
    }

    // A library the system will not let Seabass open is not a library it
    // found: macOS lists a USB stick to an app that may not read files on
    // it, and Browse Library failed on export.pdb ("could not open"). The
    // catalog that can be read is still found; the refused one is said.
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        const fs::path refused = scratch / "refused";
        makeStickShapedFolder(refused, true, true);
        const fs::path pdb = refused / "PIONEER" / "rekordbox" / "export.pdb";
        assert(seabass::infrastructure::probeReadAccess(pdb) == seabass::infrastructure::ReadAccess::Readable);
        assert(seabass::infrastructure::probeReadAccess(refused / "nothing-here")
               == seabass::infrastructure::ReadAccess::Missing);
        fs::permissions(pdb, fs::perms::none, fs::perm_options::replace);
        assert(seabass::infrastructure::probeReadAccess(pdb) == seabass::infrastructure::ReadAccess::Denied);
        {
            MediaController controller;
            assert(controller.openFolder(pathToQString(refused)).isEmpty());
            const auto *model = controller.sticksModel();
            const int row = rowForMountPoint(*model, pathToUtf8(refused));
            assert(row >= 0);
            const auto &stick = model->sticks()[static_cast<size_t>(row)];
            assert(!stick.rekordboxPath.has_value());
            assert(stick.enginePath.has_value());
            assert(stick.libraryAccessDenied);
            assert(model->data(model->index(row), DetectedStickListModel::LibraryAccessDeniedRole).toBool());
            assert(!model->data(model->index(row), DetectedStickListModel::HasRekordboxRole).toBool());
        }
        // Nothing readable at all: refused with how to allow it, not with
        // "no library in that folder".
        fs::remove(refused / "Engine Library" / "Database2" / "m.db");
        {
            MediaController controller;
            const QString message = controller.openFolder(pathToQString(refused));
            assert(message == seabass::gui::LibraryAccess::deniedFolderMessage());
            assert(rowForMountPoint(*controller.sticksModel(), pathToUtf8(refused)) < 0);
        }
        fs::permissions(pdb, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
        std::cout << "case 12b (a library the system refuses is not found, and says why) OK\n";
    } else {
        // Not skipped: root opens a file with no permissions, so the
        // case cannot be built, and a check that did not run is a fail.
        std::cerr << "FAIL: case 12b needs permissions to bind, and this run is root. Run the suite as an ordinary "
                     "user.\n";
        return 1;
    }
#else
    std::cerr << "SKIPPED case 12b (a library the system refuses): POSIX permissions only, so the Linux and macOS "
                 "lanes are where it runs.\n";
#endif

    // Closing a folder by another spelling of its path. The folder is kept
    // by its native canonical path; a page hands back the forward-slash
    // one, which on Windows differs by every separator, and round 9 of the
    // shakedown found Close Folder silently doing nothing there. The
    // backslash spelling below is that Windows mismatch reproduced on this
    // platform: MediaController compares through application::samePath,
    // which folds both separators everywhere.
    {
        const std::string native = pathToUtf8(rbOnly);
        const QString backslashed = QString::fromStdString(windowsSpelling(native));
        MediaController controller;
        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        assert(rowForMountPoint(*controller.sticksModel(), native) >= 0);
        controller.closeFolder(QStringLiteral("/somewhere/else"));
        assert(rowForMountPoint(*controller.sticksModel(), native) >= 0);
        controller.closeFolder(backslashed);
        assert(rowForMountPoint(*controller.sticksModel(), native) < 0);

        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        controller.closeFolder(pathToQString(rbOnly) + QStringLiteral("/"));
        assert(rowForMountPoint(*controller.sticksModel(), native) < 0);
        std::cout << "case 13 (a folder closes by any spelling of its path) OK\n";
    }

    // The lookups a page makes with a path it holds: is my stick still
    // here, what was it called, which library is it. The list keeps the
    // native mount point and the page the forward-slash one, so on Windows
    // every one of these missed; the backslash spelling reproduces that
    // here, as in case 13.
    {
        const std::string native = pathToUtf8(rbOnly);
        const QString backslashed = QString::fromStdString(windowsSpelling(native));
        MediaController controller;
        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        const int row = rowForMountPoint(*controller.sticksModel(), native);
        assert(row >= 0);
        const QString label = QString::fromStdString(controller.sticksModel()->sticks()[static_cast<size_t>(row)].label);
        assert(!label.isEmpty());

        assert(controller.pathIsPresent(backslashed));
        assert(controller.pathIsPresent(backslashed + QStringLiteral("\\PIONEER")));
        assert(controller.pathIsPresent(pathToQString(rbOnly / "PIONEER") + QStringLiteral("/")));
        assert(!controller.pathIsPresent(pathToQString(scratch / "rb-only-not")));
        assert(controller.stickLabelForPath(backslashed + QStringLiteral("\\PIONEER")) == label);

        const QString id = controller.libraryIdForMountPoint(pathToQString(rbOnly));
        assert(!id.isEmpty());
        assert(controller.libraryIdForMountPoint(backslashed) == id);
        assert(controller.libraryIdForMountPoint(pathToQString(rbOnly) + QStringLiteral("/")) == id);
        std::cout << "case 14 (a page's path finds its stick by any spelling) OK\n";
    }

    // A browsed backup that is closed, or replaced by another library, is
    // let go of: the player hears of it first, and a read that comes late
    // does not keep the archive open again (#621). Opened again, its reader
    // is kept as before.
    {
        namespace rb = seabass::infrastructure::rekordbox;
        namespace zip = seabass::infrastructure::stick_backup;
        const fs::path archive = scratch / "TOURSTICK.zip";
        {
            zip::PosixArchiveFile file(archive, zip::PosixArchiveFile::OpenMode::ReadWrite);
            zip::Zip64Writer writer(file, {});
            writer.addDirectory("PIONEER/", 1);
            writer.finish("{}", "manifest.json", 1);
        }
        const std::string archiveName = pathToUtf8(archive);
        // Kept for the next reader, not only for this one.
        const auto kept = [&archiveName] {
            const auto reader = rb::sharedArchiveReaderFor(archiveName);
            assert(reader && "the archive opens");
            return reader.use_count() > 1;
        };
        const fs::path browsed = scratch / "browsed-and-closed";
        makeStickShapedFolder(browsed, true, false);
        assert(seabass::infrastructure::local::writeBrowsedBackupMarker(browsed, archive, browsed));
        QObject listener;
        QStringList closing;
        QObject::connect(&seabass::gui::StickEvents::instance(), &seabass::gui::StickEvents::browsedBackupClosing,
                         &listener, [&closing](const QString &root) { closing << root; });

        MediaController controller;
        assert(controller.openFolder(pathToQString(browsed)).isEmpty());
        assert(kept() && "browsed: one reader for all");
        controller.closeFolder(pathToQString(browsed));
        assert(closing == QStringList{pathToQString(browsed)} && "the player is told");
        assert(!kept() && "closed: a late read keeps nothing");
        assert(!kept() && "nor the next one");

        assert(controller.openFolder(pathToQString(browsed)).isEmpty());
        assert(kept() && "opened again: shared again");
        assert(controller.openFolder(pathToQString(rbOnly)).isEmpty());
        assert(closing.size() == 2 && !kept() && "another library in its place closes it too");
        controller.closeFolder(pathToQString(rbOnly));
        assert(closing.size() == 2 && "a folder that is no backup closes none");
        std::cout << "case 15 (a closed backup is let go of, and stays so) OK\n";
    }

    fs::remove_all(scratch);
    std::cout << "open_folder_test: all cases passed\n";
    return 0;
}
