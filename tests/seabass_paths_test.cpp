// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The layout itself. Every location Seabass writes to is decided here, so
// a change to any of them should have to be deliberate rather than a
// side effect -- these assertions are the record of what was chosen.
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::paths;

int main()
{
    const fs::path stick = "/media/dj/RV2";

    // Everything on the stick lives under one visible directory. It used
    // to be five hidden dotfiles at the stick root, which a DJ could
    // neither find nor reason about.
    assert(stickDir(stick) == stick / "Seabass");
    assert(stickBackupsDir(stick) == stick / "Seabass" / "backups");
    assert(stickCachesDir(stick) == stick / "Seabass" / "caches");
    assert(stickOrphanedDir(stick) == stick / "Seabass" / "orphaned");
    assert(stickOperationLog(stick) == stick / "Seabass" / "seabass.log");
    assert(stickPendingDeletions(stick) == stick / "Seabass" / "orphaned" / "pending-deletions.jsonl");
    assert(stickMetadataCache(stick) == stick / "Seabass" / "caches" / "metadata.jsonl");
    assert(stickBeatGridLedger(stick) == stick / "Seabass" / "beat-grids.tsv");
    assert(stickAnalysisLedger(stick) == stick / "Seabass" / "analysis.tsv.gz");
    assert(stickKeptEngineAnalysisDir(stick) == stick / "Seabass" / "engine-analysis");
    assert(stickKeptRekordboxAnalysisDir(stick) == stick / "Seabass" / "rekordbox-analysis");
    assert(stickDurationCache(stick) == stick / "Seabass" / "caches" / "durations.jsonl");
    std::cout << "case 1 (the on-stick layout) OK\n";

    // The backups directory is now two levels below the stick root, and
    // FilesystemBackupStore derives the stick root by walking back up.
    // Pinned here because getting it wrong is silent: recorded paths
    // would be stored relative to <stick>/Seabass and every restore would
    // resolve inside the Seabass directory instead of back to the file.
    assert(stickBackupsDir(stick).parent_path().parent_path() == stick);
    std::cout << "case 2 (the stick root is two levels above the backups dir) OK\n";

    // A catalog path is PIONEER or Engine Library; the stick root is its
    // parent, and both catalogs on one stick must agree on it.
    assert(stickRootForCatalogPath(seabass::pathToUtf8(stick / "PIONEER")) == seabass::pathToUtf8(stick));
    assert(stickRootForCatalogPath(seabass::pathToUtf8(stick / "Engine Library")) == seabass::pathToUtf8(stick));
    assert(stickBackupsDir(stickRootForCatalogPath(seabass::pathToUtf8(stick / "PIONEER")))
           == stickBackupsDir(stickRootForCatalogPath(seabass::pathToUtf8(stick / "Engine Library"))));
    std::cout << "case 3 (both catalogs on a stick resolve to one backups dir) OK\n";

    // The stick root a track path is built from has one spelling, however
    // the root or the catalog folder was handed over (#87, #88, #90).
    {
        int bad = 0;
        const auto expect = [&bad](const std::string &what, const std::string &got, const std::string &want) {
            if (got != want) {
                std::cerr << "FAIL: " << what << " gave \"" << got << "\", want \"" << want << "\"\n";
                ++bad;
            }
        };
#if defined(_WIN32)
        const std::string want = "D:\\";
        for (const std::string root : {"D:/", "D:\\", "D://", "D:\\\\", "D:/.", "D:/\\"}) {
            expect("normalStickRoot(\"" + root + "\")", normalStickRoot(root), want);
        }
        for (const std::string catalog : {"D:/PIONEER", "D:/PIONEER/", "D://PIONEER", "D:\\PIONEER\\",
                                          "D:/./PIONEER", "D:/Engine Library/"}) {
            expect("normalStickRootForCatalogPath(\"" + catalog + "\")", normalStickRootForCatalogPath(catalog), want);
        }
        expect("a folder root", normalStickRoot("E:/sticks//STICK/"), "E:\\sticks\\STICK");
#else
        const std::string want = "/media/dj/RV2";
        for (const std::string root : {"/media/dj/RV2", "/media/dj/RV2/", "/media/dj/RV2//", "/media//dj/RV2",
                                       "/media/./dj/RV2", "/media/dj/RV2/."}) {
            expect("normalStickRoot(\"" + root + "\")", normalStickRoot(root), want);
        }
        for (const std::string catalog : {"/media/dj/RV2/PIONEER", "/media/dj/RV2/PIONEER/", "/media/dj/RV2//PIONEER",
                                          "/media/dj/RV2/./PIONEER", "/media/dj/RV2/PIONEER//",
                                          "/media/dj/RV2/Engine Library/"}) {
            expect("normalStickRootForCatalogPath(\"" + catalog + "\")", normalStickRootForCatalogPath(catalog), want);
        }
        expect("the filesystem root", normalStickRoot("/"), "/");
        expect("a stick mounted at /", normalStickRootForCatalogPath("/PIONEER/"), "/");
#endif
        if (bad) {
            return 1;
        }
        std::cout << "case 3b (a stick root has one spelling, however it was handed over) OK\n";
    }

    // A file's spelling below the stick root is made from the two strings
    // (#180): the names below the root keep the caller's letters, the
    // root's own are compared by key and cut off by count. Through
    // std::filesystem::relative() the names were the disk's on Windows
    // under MSVC, and a root in other letters than the file's climbed out
    // with "..". Paths that are not there, so nothing could be asked of
    // the filesystem; keyed_row_lookup_test (section 15) has the link.
    {
        int bad = 0;
        const auto expect = [&bad](const std::string &root, const std::string &file,
                                   const std::optional<std::string> &want) {
            const std::optional<std::string> got = spellingBelowStickRoot(root, file);
            if (got != want) {
                std::cerr << "FAIL: spellingBelowStickRoot(\"" << root << "\", \"" << file << "\") gave "
                          << (got ? "\"" + *got + "\"" : std::string("none")) << ", want "
                          << (want ? "\"" + *want + "\"" : std::string("none")) << "\n";
                ++bad;
            }
        };
        const std::optional<std::string> none;
#if defined(_WIN32)
        expect("D:\\", "D:\\Contents\\Abba\\a.mp3", "/Contents/Abba/a.mp3");
        // The caller's letters below the root, whatever the root's are.
        expect("d:/", "D:/contents/ABBA/A.mp3", "/contents/ABBA/A.mp3");
        expect("E:\\sticks\\stick\\", "e:/Sticks/STICK/Contents/a.mp3", "/Contents/a.mp3");
        // A bare drive is its root.
        expect("D:", "D:\\Contents\\a.mp3", "/Contents/a.mp3");
        // Either separator, "." and "..".
        expect("D:/", "D:\\/Contents/./x/../a.mp3", "/Contents/a.mp3");
        // The long-path prefix on either side.
        expect("D:\\", "\\\\?\\D:\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\?\\E:\\sticks\\STICK", "E:/sticks/STICK/Contents/a.mp3", "/Contents/a.mp3");
        // Not below the root.
        expect("D:\\", "E:\\Contents\\a.mp3", none);
        expect("D:\\", "D:Contents\\a.mp3", none);
        expect("E:\\sticks\\STICK", "E:\\sticks\\STICK2\\a.mp3", none);
        expect("E:\\sticks\\STICK", "E:\\sticks\\STICK\\..\\OTHER\\a.mp3", none);
        expect("E:\\sticks\\STICK\\", "E:\\sticks\\STICK", none);
        // A stick on a network share (#187): the server and share are the
        // root's, compared by key; the long-path form of a share is
        // "\\?\UNC\server\share".
        expect("\\\\server\\share", "\\\\server\\share\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\server\\share\\", "\\\\SERVER\\Share\\Contents\\A.mp3", "/Contents/A.mp3");
        expect("//server/share", "\\\\server\\share\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\?\\UNC\\server\\share", "\\\\server\\share\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\server\\share", "\\\\?\\UNC\\server\\share\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\server\\share\\sticks\\STICK", "\\\\server\\share\\sticks\\STICK\\Contents\\a.mp3", "/Contents/a.mp3");
        expect("\\\\server\\share", "\\\\server\\share2\\a.mp3", none);
        expect("\\\\server\\share", "\\\\other\\share\\a.mp3", none);
        expect("\\\\server\\share", "D:\\share\\a.mp3", none);
        expect("D:\\", "\\\\server\\share\\a.mp3", none);
        expect("\\\\server\\share\\", "\\\\server\\share", none);
        expect("\\\\server\\share", "\\\\server\\share\\..\\other\\a.mp3", none);
#else
        expect("/media/dj/RV2", "/media/dj/RV2/Contents/Abba/a.mp3", "/Contents/Abba/a.mp3");
        // The caller's letters below the root, whatever the root's are.
        expect("/media/dj/RV2", "/media/dj/RV2/contents/ABBA/A.mp3", "/contents/ABBA/A.mp3");
        expect("/media/dj/rv2", "/media/dj/RV2/Contents/a.mp3", "/Contents/a.mp3");
        // A trailing separator, "." and "..", in either path.
        expect("/media/dj/RV2/", "/media/dj/RV2/Contents/a.mp3", "/Contents/a.mp3");
        expect("/media/./dj/RV2/x/..", "/media/dj/RV2//Contents/./x/../a.mp3", "/Contents/a.mp3");
        // A stick mounted at "/".
        expect("/", "/Contents/a.mp3", "/Contents/a.mp3");
        // Not below the root.
        expect("/media/dj/RV2", "/media/dj/RV3/Contents/a.mp3", none);
        expect("/media/dj/RV2", "/media/dj/RV22/a.mp3", none);
        expect("/media/dj/RV2", "/media/dj/RV2/../OTHER/a.mp3", none);
        expect("/media/dj/RV2", "Contents/a.mp3", none);
        expect("/media/dj/RV2/", "/media/dj/RV2", none);
#endif
        if (bad) {
            return 1;
        }
        std::cout << "case 3c (a file's spelling below the stick root is the caller's) OK\n";
    }

    // SEABASS_HOME exists so a test run can never write into the real
    // ~/Seabass. Read every call, not cached at load time.
#if defined(_WIN32)
    _putenv_s("SEABASS_HOME", "C:\\tmp\\sb");
    const fs::path fake = "C:\\tmp\\sb";
#else
    setenv("SEABASS_HOME", "/tmp/seabass-paths-test", 1);
    const fs::path fake = "/tmp/seabass-paths-test";
#endif
    assert(localRoot() == fake);
    assert(localBackupsDir() == fake / "backups");
    assert(localFullBackupsDir() == fake / "backups" / "full");
    assert(localMetadataDir() == fake / "metadata");
    assert(localBrowsedBackupsDir() == fake / "metadata" / "browsed-backups");
    assert(localExtractsDir() == fake / "metadata" / "extracts");
    std::cout << "case 4 (the local layout, and SEABASS_HOME overrides it) OK\n";

    // Without the override it is ~/Seabass -- never a bare "." scattering
    // Seabass data through whatever directory the process started in,
    // unless there is genuinely no home to find.
#if defined(_WIN32)
    _putenv_s("SEABASS_HOME", "");
#else
    unsetenv("SEABASS_HOME");
#endif
    assert(localRoot().filename() == "Seabass");
    assert(localRoot().is_absolute() || seabass::pathToUtf8(*localRoot().begin()) == ".");
    std::cout << "case 5 (the default local root is <home>/Seabass) OK\n";

    // A file is gone only from a stick that is in: pulled out, also where its
    // empty mount folder is left, nothing is known of it.
    {
        const fs::path root = seabass::testing::scratchRoot() / "seabass_paths_is_it_gone";
        const fs::path away = seabass::pathFromUtf8(seabass::pathToUtf8(root) + "-away");
        fs::remove_all(root);
        fs::remove_all(away);
        fs::create_directories(root / "Contents");
        const std::string inFolder = seabass::pathToUtf8(root / "Contents" / "Artist" / "gone.mp3");
        const std::string accented = seabass::pathToUtf8(root / "Contents" / seabass::pathFromUtf8("Caf\xc3\xa9.mp3"));
        const std::string atTheRoot = seabass::pathToUtf8(root / "gone.mp3");
        const auto answer = [&](const std::string &file) {
            FolderNames folders;
            return isItGone(file, seabass::pathToUtf8(root), folders);
        };
        using Answer = IsItGone::Answer;
        assert(answer(inFolder).answer == Answer::Gone);
        assert(answer(accented).answer == Answer::Gone);
        // Nothing but the root to tell by, until the stick has its list.
        assert(answer(atTheRoot).answer == Answer::CannotTell);
        // Or a library's folder: every folder on the way may be gone.
        for (const char *library : {"PIONEER", "Engine Library"}) {
            fs::create_directories(root / library);
            assert(answer(atTheRoot).answer == Answer::Gone);
            fs::remove(root / library);
            assert(answer(atTheRoot).answer == Answer::CannotTell);
        }
        // A folder that could not be listed (#477): the two questions agree of
        // a file that reads as not there, and one that opens is there.
        {
            using namespace seabass::infrastructure;
            const std::string open = seabass::pathToUtf8(root / "Contents" / seabass::pathFromUtf8("\xc3\x9c.mp3"));
            std::ofstream(seabass::pathFromUtf8(open)) << "audio";
            doubtAboutNameForTesting = [](const fs::path &) { return std::make_error_code(std::errc::io_error); };
            assert(nameTroubleAt(accented) == nameTroubleCode(NameTrouble::Unread) && !cannotOpenByName(nameTroubleAt(accented)));
            assert(answer(accented).answer == Answer::CannotTell);
            assert(!nameTroubleAt(open) && answer(open).answer == Answer::There);
            doubtAboutNameForTesting = nullptr;
            assert(!nameTroubleAt(accented));
            fs::remove(seabass::pathFromUtf8(open));
        }
        fs::create_directories(stickPendingDeletions(root).parent_path());
        std::ofstream(stickPendingDeletions(root)) << "";
        assert(answer(atTheRoot).answer == Answer::Gone);
        fs::rename(root, away);
        for (const bool emptyFolderLeft : {false, true}) {
            if (emptyFolderLeft) {
                fs::create_directories(root);
            }
            for (const std::string &file : {inFolder, accented, atTheRoot}) {
                const IsItGone seen = answer(file);
                assert(seen.answer == Answer::CannotTell && seen.why == "the stick was taken out");
            }
        }
        fs::remove_all(root);
        fs::remove_all(away);
        std::cout << "case 6 (nothing is gone from a stick that was taken out) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
