// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// isUnderStickRoot() is the last question asked before a file on a stick
// is deleted, whoever built the list. Its two halves are tested
// (path_key_test, stick_path_match_test); the joint between them was
// not, and the joint is where a path that normalises to something
// outside the stick could still answer "yes".
//
// Every assertion below is about one of two mistakes, and only one of
// them is recoverable:
//
//   - false for a file that IS on the stick: Clean Up leaves rubbish
//     behind, and the user runs it again.
//   - true for a file that is NOT on the stick: Seabass deletes
//     somebody's file off their internal disk.

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/cleanup/stick_containment.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using seabass::infrastructure::cleanup::FoldersOnTheWay;
using seabass::infrastructure::cleanup::foldersOnTheWay;
using seabass::infrastructure::cleanup::isUnderStickRoot;

int main()
{
    // The ordinary case.
    assert(isUnderStickRoot("/media/RV2/Contents/track.mp3", "/media/RV2"));
    assert(isUnderStickRoot("/media/RV2/PIONEER/rekordbox/export.pdb", "/media/RV2"));

    // The root itself is not something under the root. A manifest that
    // somehow recorded the mount point as an entry must not hand Clean
    // Up the whole stick to remove.
    assert(!isUnderStickRoot("/media/RV2", "/media/RV2"));
    assert(!isUnderStickRoot("/media/RV2/", "/media/RV2"));
    assert(!isUnderStickRoot("/media/RV2", "/media/RV2/"));

    // A label that is a prefix of another label is the ordinary
    // situation on a desk with several sticks. RV22 is not on RV2.
    assert(!isUnderStickRoot("/media/RV22/Contents/track.mp3", "/media/RV2"));
    assert(!isUnderStickRoot("/media/RV2-BACKUP/Contents/track.mp3", "/media/RV2"));

    // Case and separator spelling: exFAT and NTFS are case-insensitive,
    // and a manifest written on Windows carries backslashes that Linux
    // then reads back.
    assert(isUnderStickRoot("/MEDIA/rv2/CONTENTS/Track.mp3", "/media/RV2"));
    assert(isUnderStickRoot("D:\\Contents\\track.mp3", "d:/contents"));
    assert(isUnderStickRoot("D:/Contents/track.mp3", "D:\\Contents"));
    // A stick at a drive's root: "E:\" holds everything on E:.
    assert(isUnderStickRoot("E:\\Music\\x.mp3", "E:\\"));
    assert(isUnderStickRoot("E:/Music/x.mp3", "E:/"));
    assert(!isUnderStickRoot("F:\\Music\\x.mp3", "E:\\"));
    // Still case-insensitively wrong about a different stick.
    assert(!isUnderStickRoot("/media/rv22/Contents/track.mp3", "/media/RV2"));

    // Accents. macOS hands out decomposed names from an exFAT directory
    // read, so the same folder arrives spelled two ways: "Kölsch" as one
    // code point, and as "Ko" plus a combining diaeresis. Both are on
    // the stick, and a false here would mean Clean Up walked past every
    // accented folder on a stick that had been near a Mac.
    assert(isUnderStickRoot("/media/RV2/Ko\xCC\x88lsch/a.mp3", "/media/RV2"));
    assert(isUnderStickRoot("/media/RV2/K\xC3\xB6lsch/a.mp3", "/media/RV2"));
    assert(isUnderStickRoot("/media/K\xC3\xB6lsch/a.mp3", "/media/Ko\xCC\x88lsch"));

    // Padded paths. export.pdb keeps its strings in fixed-length fields
    // and pads them with spaces or NULs, so a path straight out of a
    // rekordbox catalog arrives longer than the file's real name.
    assert(isUnderStickRoot("/media/RV2/Contents/track.mp3   ", "/media/RV2"));
    assert(isUnderStickRoot(std::string("/media/RV2/Contents/track.mp3\0\0", 31), "/media/RV2"));

    // The one that would be a disaster. A manifest records absolute
    // paths; a mount point can move underneath it; and nothing stops a
    // recorded path carrying "..". Normalising must happen BEFORE the
    // containment test, not after, or this reads as a file on the stick.
    assert(!isUnderStickRoot("/media/RV2/../../etc/passwd", "/media/RV2"));
    assert(!isUnderStickRoot("/media/RV2/Contents/../../../home/sebas/Music/a.mp3", "/media/RV2"));
    // The same trick that comes back onto the stick is genuinely on it.
    assert(isUnderStickRoot("/media/RV2/Contents/../Contents/track.mp3", "/media/RV2"));
    assert(isUnderStickRoot("/media/RV2/./Contents//track.mp3", "/media/RV2"));

    // An empty root is what the locator reports for a stick that is
    // present but not mounted. It must not answer for every path there
    // is, and an empty path must not be on every stick there is.
    assert(!isUnderStickRoot("/media/RV2/Contents/track.mp3", ""));
    assert(!isUnderStickRoot("", "/media/RV2"));
    assert(!isUnderStickRoot("", ""));
    // A root that normalises away to nothing is the same situation.
    assert(!isUnderStickRoot("/media/RV2/Contents/track.mp3", "   "));

    // A relative path is not on any stick: there is no root it could be
    // compared against, and resolving it against the process's working
    // directory is exactly the guess this must not make.
    assert(!isUnderStickRoot("Contents/track.mp3", "/media/RV2"));

    // foldersOnTheWay() asks what isUnderStickRoot() cannot: whether the
    // folders between the root and the file are the stick's own (#179).
    // A spelling under the root that runs through a link may name any
    // file at all, and whatever cannot be told is not the stick's.
    {
        namespace fs = std::filesystem;
        using seabass::pathToUtf8;
        const fs::path stick = seabass::testing::scratchRoot() / "seabass_stick_containment_test";
        const fs::path music = seabass::testing::scratchRoot() / "seabass_stick_containment_test_music";
        seabass::infrastructure::removeTreeBestEffort(stick);
        fs::create_directories(stick / "Contents" / "Real");
        fs::create_directories(music);
        std::ofstream(stick / "Contents" / "Real" / "own.mp3") << "on the stick";
        std::ofstream(stick / "top.mp3") << "on the stick";
        std::ofstream(stick / "notes.txt") << "a file, not a folder";
        std::ofstream(music / "original.mp3") << "the user's own file";
        const bool noLinks = seabass::testing::diskHoldsNoLinks(stick);
        if (noLinks) {
            std::cout << "stick_containment_test: a file reached through a linked folder NOT CHECKED here: "
                         "this disk holds no links\n";
        } else {
            const std::string notLinked = seabass::testing::linkFolder(music, stick / "Contents" / "Linked");
            if (!notLinked.empty()) {
                std::cerr << notLinked << "\n";
            }
            assert(notLinked.empty() && "a check that cannot make its link has checked nothing");
        }

        const std::string root = pathToUtf8(stick);
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "Real" / "own.mp3"), root) == FoldersOnTheWay::SticksOwn);
        assert(foldersOnTheWay(pathToUtf8(stick / "top.mp3"), root) == FoldersOnTheWay::SticksOwn);
        // The root spelled with a trailing separator is the same root.
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "Real" / "own.mp3"), root + "/")
               == FoldersOnTheWay::SticksOwn);
        if (!noLinks) {
            assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "Linked" / "original.mp3"), root)
                   == FoldersOnTheWay::ThroughLink);
        }
        // ".." after a link leads to the target's parent, wherever that is.
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "Linked" / ".." / "Real" / "own.mp3"), root)
               == FoldersOnTheWay::CannotTell);
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "." / "Real" / "own.mp3"), root)
               == FoldersOnTheWay::CannotTell);
        // A file where a folder should be, a folder that is not there, a
        // path off the stick: none is known to be the stick's own.
        assert(foldersOnTheWay(pathToUtf8(stick / "notes.txt" / "x.mp3"), root) == FoldersOnTheWay::CannotTell);
        assert(foldersOnTheWay(pathToUtf8(stick / "Missing" / "x.mp3"), root) == FoldersOnTheWay::CannotTell);
        assert(foldersOnTheWay(pathToUtf8(music / "original.mp3"), root) == FoldersOnTheWay::NotTheStick);
        assert(foldersOnTheWay(pathToUtf8(stick / "top.mp3"), "") == FoldersOnTheWay::NotTheStick);

        // Every folder between the root and the file is checked, however
        // the root is spelled and whatever the folders are called. The
        // folders are counted from the root, never found by comparing
        // keys: a key drops trailing spaces, so a top-level folder named
        // " " once keyed as the root itself and was never looked at.
        const std::string upperRoot = pathToUtf8(stick.parent_path() / "SEABASS_STICK_CONTAINMENT_TEST");
        const fs::path linkedFile = stick / "Contents" / "Linked" / "original.mp3";
        const fs::path ownFile = stick / "Contents" / "Real" / "own.mp3";
        // The root in another letter case. Where the filesystem folds case
        // it is the same folder, and the folders checked are the file's,
        // the ones the removal goes through. Where it does not, it is
        // another folder (here, none at all), and the file is not on it.
        const bool foldsCase = fs::exists(seabass::pathFromUtf8(upperRoot));
        std::cout << "stick_containment_test: the scratch folder " << (foldsCase ? "folds case" : "keeps case")
                  << "\n";
        const FoldersOnTheWay elsewhereUpper = foldsCase ? FoldersOnTheWay::ThroughLink : FoldersOnTheWay::CannotTell;
        if (!noLinks) {
            assert(foldersOnTheWay(pathToUtf8(linkedFile), upperRoot) == elsewhereUpper);
        }
        assert(foldersOnTheWay(pathToUtf8(ownFile), upperRoot)
               == (foldsCase ? FoldersOnTheWay::SticksOwn : FoldersOnTheWay::CannotTell));
        if (!noLinks) {
            assert(foldersOnTheWay(pathToUtf8(linkedFile), root + "/") == FoldersOnTheWay::ThroughLink);
            assert(foldersOnTheWay(pathToUtf8(linkedFile), root + "//") == FoldersOnTheWay::ThroughLink);
        }
        // A root whose name ends in a space keys as the same root (the key
        // drops trailing spaces), so the spelling check calls the file
        // under it; but on POSIX it is another folder, and the file is not
        // on it. The names are counted alike, so only spelling tells.
        assert(isUnderStickRoot(pathToUtf8(ownFile), root + " "));
        assert(foldersOnTheWay(pathToUtf8(ownFile), root + " ") == FoldersOnTheWay::NotTheStick);
#if defined(_WIN32)
        // Either separator on either side.
        std::string backslashed = root;
        std::replace(backslashed.begin(), backslashed.end(), '/', '\\');
        std::string forward = pathToUtf8(linkedFile);
        std::replace(forward.begin(), forward.end(), '\\', '/');
        if (!noLinks) {
            assert(foldersOnTheWay(forward, backslashed) == FoldersOnTheWay::ThroughLink);
            assert(foldersOnTheWay(pathToUtf8(linkedFile), backslashed + "\\") == FoldersOnTheWay::ThroughLink);
        }
        // Windows drops a trailing dot or space from a folder's name unless
        // the path carries the \\?\ prefix, which longPathSafe() adds by
        // length: the folder checked and the folder removed through could
        // then be two. Such a name is refused outright. Each one below
        // resolves, as written, to a real folder of the stick (" " to the
        // root, "Contents." to Contents, "Real " to Real), so without the
        // refusal the answer would be SticksOwn.
        for (const char *name : {" ", "  ", "Contents.", "Contents "}) {
            assert(foldersOnTheWay(pathToUtf8(stick / name / "x.mp3"), root) == FoldersOnTheWay::NameWindowsAlters);
        }
        for (const char *name : {" ", "Real.", "Real "}) {
            assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / name / "own.mp3"), root)
                   == FoldersOnTheWay::NameWindowsAlters);
        }
        // A colon names a stream of the folder before it. This one only
        // pins the answer: no stream is made, so without the refusal it
        // would be CannotTell rather than SticksOwn, and cannot go red.
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents:stream" / "x.mp3"), root)
               == FoldersOnTheWay::NameWindowsAlters);
#else
        // Names the system keeps as they are: each one a folder of its own,
        // checked like any other.
        for (const char *name : {" ", "Linked.", "Linked "}) {
            const fs::path top = stick / name;
            const fs::path nested = stick / "Contents" / "  " / name;
            fs::create_directories(stick / "Contents" / "  ");
            const std::string notLinkedTop = seabass::testing::linkFolder(music, top);
            const std::string notLinkedNested = seabass::testing::linkFolder(music, nested);
            assert(notLinkedTop.empty() && notLinkedNested.empty());
            assert(foldersOnTheWay(pathToUtf8(top / "original.mp3"), root) == FoldersOnTheWay::ThroughLink);
            assert(foldersOnTheWay(pathToUtf8(top / "original.mp3"), upperRoot) == elsewhereUpper);
            assert(foldersOnTheWay(pathToUtf8(top / "original.mp3"), root + "/") == FoldersOnTheWay::ThroughLink);
            assert(foldersOnTheWay(pathToUtf8(nested / "original.mp3"), root) == FoldersOnTheWay::ThroughLink);
            const std::string notUnlinkedTop = seabass::testing::unlinkFolder(top);
            const std::string notUnlinkedNested = seabass::testing::unlinkFolder(nested);
            assert(notUnlinkedTop.empty() && notUnlinkedNested.empty());
        }
        // The folder "  " itself, a real one, then a link in its place.
        fs::create_directories(stick / "Contents" / "  " / "Album");
        std::ofstream(stick / "Contents" / "  " / "Album" / "own.mp3") << "on the stick";
        assert(foldersOnTheWay(pathToUtf8(stick / "Contents" / "  " / "Album" / "own.mp3"), root)
               == FoldersOnTheWay::SticksOwn);
        // A backslash is part of a name here, while the spelling check
        // folds it into a separator. After the root's own separator this
        // names one file directly in the root, which is on the stick, not
        // the linked file's path.
        const std::string inRoot = pathToUtf8(stick) + "/Contents\\Linked\\original.mp3";
        assert(isUnderStickRoot(inRoot, root));
        assert(foldersOnTheWay(inRoot, root) == FoldersOnTheWay::SticksOwn);
        // Joined straight onto the root's last name it is a file BESIDE
        // the stick, in the folder that holds it, which the spelling check
        // still calls under the root. Counting names sees the root's last
        // name is not the root's.
        const std::string beside = pathToUtf8(stick) + "\\Contents\\Linked\\original.mp3";
        assert(isUnderStickRoot(beside, root));
        assert(foldersOnTheWay(beside, root) == FoldersOnTheWay::NotTheStick);
#endif

        if (!noLinks) {
            const std::string notUnlinked = seabass::testing::unlinkFolder(stick / "Contents" / "Linked");
            assert(notUnlinked.empty());
        }
        std::ifstream in(music / "original.mp3");
        std::string bytes;
        std::getline(in, bytes);
        assert(bytes == "the user's own file");
        seabass::infrastructure::removeTreeBestEffort(stick);
        seabass::infrastructure::removeTreeBestEffort(music);
    }

    // The file's leading names must be the root's own folder, not only a
    // spelling that folds to the same key. On a case-sensitive filesystem
    // "STICK" beside "Stick" is another folder, which nothing below the
    // root would ever look at; given "Stick" as the root, a file spelled
    // under "STICK" is not on it. Where the filesystem folds case the two
    // spellings are one folder, and the file is.
    {
        namespace fs = std::filesystem;
        using seabass::pathToUtf8;
        const fs::path base = seabass::testing::scratchRoot() / "seabass_stick_containment_case";
        seabass::infrastructure::removeTreeBestEffort(base);
        fs::create_directories(base / "Stick" / "Contents");
        const bool foldsCase = fs::exists(base / "STICK");
        fs::create_directories(base / "STICK" / "Contents");
        std::ofstream(base / "STICK" / "Contents" / "x.mp3") << "in STICK";
        std::cout << "stick_containment_test: Stick and STICK are " << (foldsCase ? "one folder" : "two folders")
                  << "\n";
        assert(isUnderStickRoot(pathToUtf8(base / "STICK" / "Contents" / "x.mp3"), pathToUtf8(base / "Stick")));
        assert(foldersOnTheWay(pathToUtf8(base / "STICK" / "Contents" / "x.mp3"), pathToUtf8(base / "Stick"))
               == (foldsCase ? FoldersOnTheWay::SticksOwn : FoldersOnTheWay::NotTheStick));
        seabass::infrastructure::removeTreeBestEffort(base);
    }

    // Each answer has its own reason, said plainly.
    {
        using seabass::infrastructure::cleanup::whyNotTheSticksOwn;
        assert(whyNotTheSticksOwn(FoldersOnTheWay::SticksOwn).empty());
        assert(whyNotTheSticksOwn(FoldersOnTheWay::ThroughLink).find("link") != std::string::npos);
        assert(whyNotTheSticksOwn(FoldersOnTheWay::NotTheStick).find("another folder") != std::string::npos);
        assert(whyNotTheSticksOwn(FoldersOnTheWay::NameWindowsAlters).find("dot or a space") != std::string::npos);
        assert(whyNotTheSticksOwn(FoldersOnTheWay::CannotTell).find("could be checked") != std::string::npos);
    }

    std::cout << "stick_containment_test passed\n";
    return 0;
}
