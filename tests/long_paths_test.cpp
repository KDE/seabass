// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Covers the three things that break on Windows once a path passes the
// classic MAX_PATH of 260 characters. Every case builds a tree ~300
// characters deep with each individual component well under NAME_MAX, so
// the same tree is legal on Linux -- there these cases simply exercise
// long names and pass without exercising the prefix logic at all.

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h.
#include "folder_link.hpp"

using namespace seabass::infrastructure;
using seabass::application::CancellationToken;
using seabass::infrastructure::stick_backup::TreeEntry;
using seabass::infrastructure::stick_backup::TreeWalk;
using seabass::infrastructure::stick_backup::walkStickTree;
namespace fs = std::filesystem;

namespace
{

// Six 40-character segments under `root`, created one level at a time
// the way a real library grows. Six, not five: under /tmp on Linux five
// stop at 242 characters, short of the 260 the cases below rely on.
// Returns the deepest directory.
fs::path makeDeepTree(const fs::path &root)
{
    std::error_code ec;
    fs::path dir = fs::absolute(root);
    fs::create_directories(dir, ec);
    for (char c = 'a'; c < 'g'; ++c) {
        dir = dir / std::string(40, c);
        fs::create_directories(longPathSafe(dir), ec);
        assert(!ec);
    }
    return dir;
}

void writeThrough(const fs::path &path, const std::string &content)
{
    // Not std::ofstream: it takes the path as given and cannot reach one
    // that needs the prefix.
    std::error_code ec;
    fs::path full = longPathSafe(path);
    std::filesystem::remove(full, ec);
#if defined(_WIN32)
    FILE *f = _wfopen(full.c_str(), L"wb");  // narrow-ok: the wide CRT call, on the path's own wchar_t
#else
    FILE *f = std::fopen(full.c_str(), "wb");  // narrow-ok: POSIX branch, the path's own native bytes
#endif
    assert(f != nullptr);
    std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
}

fs::path freshRoot(const std::string &name)
{
    fs::path root = seabass::testing::scratchRoot() / ("seabass_long_paths_test_" + name);
    // Deliberately not fs::remove_all -- see the case 1 comment.
    removeTreeBestEffort(root);
    std::error_code ec;
    fs::create_directories(root, ec);
    return root;
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A link made the way every test here makes one, or the test fails: a
// check that cannot make its link has checked nothing.
void makeLink(const fs::path &target, const fs::path &at)
{
    const std::string why = seabass::testing::linkFolder(target, at);
    if (!why.empty()) {
        std::cerr << "long_paths_test: " << why << "\n";
    }
    assert(why.empty());
}

}  // namespace

int main()
{
    // The parts that need a link are left out, and named, on a disk that holds none.
    const bool noLinks = seabass::testing::diskHoldsNoLinks(seabass::testing::scratchRoot());

    // ---- removeTreeBestEffort finishes where remove_all cannot ----
    {
        fs::path root = freshRoot("remove");
        fs::path deep = makeDeepTree(root);
        writeThrough(deep / "track.mp3", "x");
        assert(deep.native().size() > 260);
        assert(fs::exists(longPathSafe(deep / "track.mp3")));

        const std::uintmax_t removed = removeTreeBestEffort(root);
        // 6 directories + the root + the file.
        assert(removed == 8);
        assert(!fs::exists(longPathSafe(root)));
        assert(!fs::exists(root));
        // Not asserted by running it: fs::remove_all on this same tree
        // never returns on Windows, so a test that called it to compare
        // would hang the suite rather than fail it.
        std::cout << "case 1 (removeTreeBestEffort deletes a tree past MAX_PATH and reports the count) OK\n";
    }

    // ---- DirectoryReader lists the directory it was asked about ----
    {
        fs::path root = freshRoot("read");
        fs::path deep = makeDeepTree(root);
        writeThrough(deep / "ONE.txt", "1");
        writeThrough(deep / "TWO.txt", "2");
        assert(deep.native().size() > 260);

        std::error_code ec;
        DirectoryReader reader(deep, ec);
        assert(!ec);
        std::set<std::string> names;
        fs::path child;
        std::error_code readEc;
        while (reader.next(child, readEc)) {
            names.insert(seabass::pathToUtf8(child.filename()));
        }
        assert(!readEc);
        // The exact-set assertion is the point. std::filesystem's
        // directory_iterator does not fail on a prefixed path -- it
        // silently lists the process's current working directory and
        // reports success, so a "did it find ONE.txt" check would pass
        // against a completely wrong directory whenever the build tree
        // happened to contain a file by that name. Only requiring that
        // nothing else came back catches it.
        assert((names == std::set<std::string>{"ONE.txt", "TWO.txt"}));
        removeTreeBestEffort(root);
        std::cout << "case 2 (DirectoryReader past MAX_PATH lists exactly that directory) OK\n";
    }

    // ---- The stick walker descends past MAX_PATH ----
    {
        fs::path root = freshRoot("walk");
        fs::path stick = fs::absolute(root / "stick");
        std::error_code ec;
        fs::create_directories(stick / "Contents", ec);
        writeThrough(stick / "Contents" / "short.mp3", "short");
        fs::path deep = makeDeepTree(stick / "Contents");
        writeThrough(deep / "deep.mp3", std::string(2048, 'D'));
        assert((deep / "deep.mp3").native().size() > 260);

        TreeWalk walk = walkStickTree(stick, CancellationToken::none());
        // Nothing may be reported as unreadable: before DirectoryReader,
        // the deepest directory came back as "No such file or directory"
        // and deep.mp3 was simply absent from the walk -- which reached
        // the user as a warning on a backup that still reported Complete,
        // with the track missing from the archive.
        for (const std::string &skipped : walk.skipped) {
            std::cerr << "unexpectedly skipped: " << skipped << "\n";
        }
        assert(walk.skipped.empty());

        std::set<std::string> paths;
        for (const TreeEntry &entry : walk.entries) {
            paths.insert(entry.relativePath);
        }
        assert(paths.count("Contents/short.mp3") == 1);
        std::string deepRelative = "Contents";
        for (char c = 'a'; c < 'g'; ++c) {
            deepRelative += "/" + std::string(40, c);
        }
        assert(paths.count(deepRelative) == 1);
        assert(paths.count(deepRelative + "/deep.mp3") == 1);
        for (const TreeEntry &entry : walk.entries) {
            if (entry.relativePath == deepRelative + "/deep.mp3") {
                assert(!entry.isDirectory && entry.size == 2048);
            }
        }
        removeTreeBestEffort(root);
        std::cout << "case 3 (walkStickTree reaches a file past MAX_PATH, with nothing skipped) OK\n";
    }

    // ---- directoryTreeSizeBytes counts what is really there ----
    {
        fs::path root = freshRoot("size");
        writeThrough(root / "shallow.bin", std::string(100, 's'));
        fs::path deep = makeDeepTree(root);
        writeThrough(deep / "deep.bin", std::string(2000, 'd'));
        assert((deep / "deep.bin").native().size() > 260);

        // An exact total, not a lower bound. fs::recursive_directory_iterator
        // gets this wrong in both directions at once on Windows: it misses
        // deep.bin, and where it wanders into the working directory it can
        // add sizes of files that are not in this tree at all. Only an
        // exact figure distinguishes "counted the right files" from
        // "happened to reach a plausible number".
        assert(directoryTreeSizeBytes(root) == 2100);

        // A single file answers with its own size, and a path that is not
        // there answers zero rather than (uintmax_t)-1, which is what
        // fs::file_size reports on failure and what the old caller added
        // straight into its running total.
        assert(directoryTreeSizeBytes(deep / "deep.bin") == 2000);
        assert(directoryTreeSizeBytes(root / "does-not-exist") == 0);

        removeTreeBestEffort(root);
        std::cout << "case 4 (directoryTreeSizeBytes totals a tree past MAX_PATH exactly) OK\n";
    }

    // ---- folderKind tells a folder of its own from a link (#179) ----
    // The one question every walk and every deletion on a stick asks
    // before it goes into a folder. Asked of the system, so a junction
    // on Windows is a link here as a symlink is on Linux and macOS.
    {
        fs::path root = freshRoot("folder_kind");
        const fs::path outside = root / "outside";
        fs::create_directories(outside);
        writeThrough(outside / "kept.mp3", "the user's own file");
        writeThrough(root / "file.txt", "a file");
        fs::create_directories(root / "real");

        if (noLinks) {
            std::cout << "case 5: links to a folder, to a file and to nothing NOT CHECKED here: this disk holds no links\n";
        } else {
            makeLink(outside, root / "to-folder");
            makeLink(root / "file.txt", root / "to-file");
            fs::create_directories(root / "gone");
            makeLink(root / "gone", root / "dangling");
            fs::remove(root / "gone");
        }

        std::error_code ec;
        assert(folderKind(root / "real", ec) == FolderKind::RealFolder && !ec);
        assert(isRealFolder(root / "real", ec) && !ec);
        if (!noLinks) {
            assert(folderKind(root / "to-folder", ec) == FolderKind::Link && !ec);
            assert(!isRealFolder(root / "to-folder", ec) && !ec);
            assert(folderKind(root / "to-file", ec) == FolderKind::Link && !ec);
            assert(folderKind(root / "dangling", ec) == FolderKind::Link && !ec);
            assert(isLink(root / "to-folder", ec) && !ec);
            assert(isLink(root / "dangling", ec) && !ec);
        }
        assert(!isLink(root / "file.txt", ec) && !ec);
        assert(!isLink(root / "real", ec) && !ec);
        assert(!isLink(root / "missing", ec) && !ec);
        assert(folderKind(root / "file.txt", ec) == FolderKind::Other && !ec);
        assert(folderKind(root / "missing", ec) == FolderKind::Other && !ec);
        assert(!isRealFolder(root / "missing", ec) && !ec);
        // A trailing separator asks the system about what a name leads to
        // (lstat of "to-folder/" follows the link): folderKind answers for
        // the name all the same.
        if (!noLinks) {
            assert(folderKind(seabass::pathFromUtf8(seabass::pathToUtf8(root / "to-folder") + "/"), ec) == FolderKind::Link
                   && !ec);
            assert(folderKind(seabass::pathFromUtf8(seabass::pathToUtf8(root / "to-folder") + "//"), ec) == FolderKind::Link
                   && !ec);
        }
        assert(folderKind(seabass::pathFromUtf8(seabass::pathToUtf8(root / "real") + "/"), ec)
                   == FolderKind::RealFolder
               && !ec);
        // A root's own separator stays: "/" (or the drive's root) is a folder.
        assert(folderKind(fs::path(root.root_name()) / root.root_directory(), ec) == FolderKind::RealFolder && !ec);
        // A folder past MAX_PATH is still a folder: the question goes
        // through longPathSafe() like every other.
        const fs::path deep = makeDeepTree(root / "deep");
        assert(folderKind(deep, ec) == FolderKind::RealFolder && !ec);

        if (!noLinks) {
            // A symbolic link to a file, as linkFile() makes it on every
            // toolchain: a link, though MinGW's library calls it a regular file.
            const std::string notLinkedFile = seabass::testing::linkFile(root / "file.txt", root / "file-link.txt");
            if (!notLinkedFile.empty()) {
                std::cerr << "long_paths_test: " << notLinkedFile << "\n";
            }
            assert(notLinkedFile.empty());
            assert(isLink(root / "file-link.txt", ec) && !ec);
            assert(folderKind(root / "file-link.txt", ec) == FolderKind::Link && !ec);
            fs::remove(root / "file-link.txt");

            for (const char *name : {"to-folder", "to-file", "dangling"}) {
                const std::string why = seabass::testing::unlinkFolder(root / name);
                assert(why.empty());
            }
        }
        assert(bytesOf(outside / "kept.mp3") == "the user's own file");
        assert(bytesOf(root / "file.txt") == "a file");
        removeTreeBestEffort(root);
        std::cout << "case 5 (folderKind: a folder, links to a folder, to a file and to nothing, a file, "
                     "nothing) OK\n";
    }

    // ---- removeTreeBestEffort never goes through a link (#186) ----
    // A link inside the tree is removed as the name it is; what it leads to
    // stays, whichever standard library the build has.
    if (noLinks) {
        std::cout << "case 6 (removeTreeBestEffort over a tree with links in it) NOT CHECKED here: this disk holds no links\n";
    } else {
        fs::path root = freshRoot("remove_links");
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "sub");
        writeThrough(outside / "kept.mp3", "the user's own file");
        writeThrough(outside / "sub" / "kept-too.mp3", "another");
        const fs::path tree = root / "tree";
        fs::create_directories(tree / "inner");
        writeThrough(tree / "inner" / "own.txt", "part of the tree");
        makeLink(outside, tree / "inner" / "to-folder");
        fs::create_directories(root / "gone");
        makeLink(root / "gone", tree / "dangling");
        fs::remove(root / "gone");

        removeTreeBestEffort(tree);

        std::error_code ec;
        assert(!fs::exists(fs::symlink_status(tree, ec)));
        assert(bytesOf(outside / "kept.mp3") == "the user's own file");
        assert(bytesOf(outside / "sub" / "kept-too.mp3") == "another");
        removeTreeBestEffort(root);
        std::cout << "case 6 (removeTreeBestEffort removes links as names, never what they lead to) OK\n";
    }

    // ---- removeTree: the link as the top path, a read-only file, the error result (#186) ----
    {
        fs::path root = freshRoot("remove_tree");
        const fs::path outside = root / "outside";
        fs::create_directories(outside);
        writeThrough(outside / "kept.mp3", "the user's own file");
        // The path handed in is itself a link: the name goes, the target stays.
        std::error_code ec;
        if (noLinks) {
            std::cout << "case 7: a link as the top path NOT CHECKED here: this disk holds no links\n";
        } else {
            makeLink(outside, root / "top-link");
            const auto linkResult = removeTree(root / "top-link");
            assert(linkResult.ok());
            assert(linkResult.removed == 1);
            assert(!fs::exists(fs::symlink_status(root / "top-link", ec)));
            assert(bytesOf(outside / "kept.mp3") == "the user's own file");
        }

        // A read-only file does not stop the removal.
        const fs::path tree = root / "tree";
        fs::create_directories(tree / "inner");
        writeThrough(tree / "inner" / "locked.txt", "read-only");
        fs::permissions(tree / "inner" / "locked.txt", fs::perms::owner_read, fs::perm_options::replace, ec);
        const auto readOnly = removeTree(tree);
        assert(readOnly.ok());
        assert(readOnly.removed == 3);
        assert(!fs::exists(fs::symlink_status(tree, ec)));

        // Nothing there is nothing to remove, not an error.
        const auto none = removeTree(root / "never-was");
        assert(none.ok() && none.removed == 0);

#if defined(_WIN32)
        // A file another program holds open cannot be deleted: that is
        // told, with the entry, and the rest of the tree still goes.
        const fs::path stuck = root / "stuck";
        fs::create_directories(stuck);
        writeThrough(stuck / "free.txt", "free");
        writeThrough(stuck / "held.txt", "held");
        {
            std::ifstream holder(stuck / "held.txt", std::ios::binary);
            assert(holder.is_open());
            const auto held = removeTree(stuck);
            assert(!held.ok());
            assert(held.failedAt.filename() == "held.txt");
            assert(!fs::exists(stuck / "free.txt", ec));
        }
        assert(removeTree(stuck).ok());
        assert(!fs::exists(fs::symlink_status(stuck, ec)));
#endif
        removeTreeBestEffort(root);
        std::cout << "case 7 (removeTree: link as top path, read-only file, nothing there, a held file is told) OK\n";
    }

    // ---- removeTree(path, root): no link between the root and the path (#186) ----
    // removeTree(path) takes a link inside the tree as a name, but the
    // system follows a link on the way *to* the path before the walk
    // starts. With "door" a link, root/door/victim/sub is a folder in the
    // place door leads to; a check of the parent alone (root/door/victim, a
    // real folder there) let that through. And the root itself may be a
    // link: a backups folder the user moved and linked back, /tmp on macOS.
    {
        const fs::path root = freshRoot("remove_tree_anchored");
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "victim" / "sub");
        writeThrough(outside / "victim" / "sub" / "kept.mp3", "the user's own file");
        writeThrough(outside / "victim" / "kept-too.mp3", "another");
        const fs::path base = root / "base";
        fs::create_directories(base);
        std::error_code ec;
        if (noLinks) {
            std::cout << "case 9: a link on the way, and a root that is a link, NOT CHECKED here: this disk holds no links\n";
        } else {
            makeLink(outside, base / "door");

            // A link in the middle, two folders up from the path and one up.
            for (const fs::path &target : {base / "door" / "victim" / "sub", base / "door" / "victim",
                                           base / "door" / "victim" / "sub" / ""}) {
                const auto refused = removeTree(target, base);
                assert(!refused.ok());
                assert(refused.removed == 0);
                assert(refused.error == TreeRemovalRefusal::ThroughLink);
                assert(refused.failedAt == base / "door");
                // The reason says it was a link, and which one.
                const std::string why = refused.why();
                assert(why.find("link") != std::string::npos);
                assert(why.find(seabass::pathToUtf8(base / "door")) != std::string::npos);
            }
            assert(removeTreeBestEffort(base / "door" / "victim", base) == 0);
            assert(bytesOf(outside / "victim" / "sub" / "kept.mp3") == "the user's own file");
            assert(bytesOf(outside / "victim" / "kept-too.mp3") == "another");

            // The link at the end of the path is still removed as a name, also
            // spelled with a trailing separator (lstat follows "door/").
            const auto lastIsLink = removeTree(base / "door" / "", base);
            assert(lastIsLink.ok() && lastIsLink.removed == 1);
            assert(!fs::exists(fs::symlink_status(base / "door", ec)));
            assert(bytesOf(outside / "victim" / "sub" / "kept.mp3") == "the user's own file");
        }

        // Not inside the root: the root itself, a ".." on the way, elsewhere.
        fs::create_directories(base / "a");
        fs::create_directories(root / "sibling");
        writeThrough(root / "sibling" / "kept.txt", "kept");
        for (const fs::path &target : {base, base / "a" / ".." / ".." / "sibling", root / "sibling"}) {
            const auto refused = removeTree(target, base);
            assert(!refused.ok());
            assert(refused.error == TreeRemovalRefusal::OutsideRoot);
        }
        assert(bytesOf(root / "sibling" / "kept.txt") == "kept");
        assert(fs::is_directory(base / "a"));

        if (!noLinks) {
            // A root that is a link is the place the caller chose: what is in
            // it goes, the link and the folder it leads to stay.
            const fs::path realBase = root / "real-base";
            fs::create_directories(realBase / "record" / "inner");
            writeThrough(realBase / "record" / "inner" / "backup.zip", "zip");
            makeLink(realBase, root / "linked-base");
            const auto throughLinkedRoot = removeTree(root / "linked-base" / "record" / "inner", root / "linked-base");
            assert(throughLinkedRoot.ok() && throughLinkedRoot.removed == 2);
            const auto wholeRecord = removeTree(root / "linked-base" / "record", root / "linked-base");
            assert(wholeRecord.ok() && wholeRecord.removed == 1);
            assert(!fs::exists(realBase / "record", ec));
            assert(fs::is_directory(realBase));
            assert(fs::exists(fs::symlink_status(root / "linked-base", ec)));
        }

        // Nothing there is nothing to remove, as for removeTree(path).
        const auto none = removeTree(base / "never" / "was", base);
        assert(none.ok() && none.removed == 0);

        removeTreeBestEffort(root);
        std::cout << "case 9 (removeTree(path, root): a link on the way is refused and named, a linked root is "
                     "not) OK\n";
    }

#if !defined(_WIN32)
    // ---- removeTree(path, root): a folder swapped for a link in the gap (#186) ----
    // The folders on the way are looked at, and the removal begins a moment later; another program may
    // swap one of them for a link in between. The hook makes that moment: removeTree must never remove
    // what the link leads to.
    {
        const fs::path root = freshRoot("remove_tree_gap_on_the_way");
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "victim" / "inner");
        writeThrough(outside / "victim" / "inner" / "kept.txt", "the user's own file");
        const fs::path base = root / "base";
        fs::create_directories(base / "door" / "victim");
        writeThrough(base / "door" / "victim" / "gone.txt", "ours");
        bool swapped = false;
        setTreeRemovalGapForTesting([&](const fs::path &at, TreeGap gap) {
            if (!swapped && gap == TreeGap::BeforeRemoval && at == base / "door") {
                swapped = true;
                fs::rename(base / "door", base / "door-moved");
                makeLink(outside, base / "door");
            }
        });
        const auto result = removeTree(base / "door" / "victim", base);
        setTreeRemovalGapForTesting({});
        assert(swapped && "the hook ran in the gap");
        const bool kept = fs::exists(outside / "victim" / "inner" / "kept.txt");
        if (!kept) {
            std::cerr << "a folder swapped for a link between the check and the removal was followed: "
                      << result.removed << " removed\n";
        }
        assert(kept && "what the swapped-in link leads to is not removed");
        // And what is done instead is said: the removal goes on in the folder that was held open (what the
        // path led to when it was checked), so the victim there is gone and the result is ok.
        assert(result.ok() && result.removed == 2);  // gone.txt and victim
        assert(!fs::exists(base / "door-moved" / "victim") && "the folder that was checked is the one removed from");
        removeTreeBestEffort(root);
        std::cout << "case 10 (removeTree(path, root): a folder on the way swapped for a link in the gap is not followed) OK\n";
    }

    // ---- removeTree: a folder of the tree swapped for a link before it is listed (#186) ----
    {
        const fs::path root = freshRoot("remove_tree_gap_in_the_tree");
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "stuff");
        writeThrough(outside / "stuff" / "kept.txt", "the user's own file");
        const fs::path base = root / "base";
        fs::create_directories(base / "record" / "sub");
        writeThrough(base / "record" / "sub" / "gone.txt", "ours");
        writeThrough(base / "record" / "top.txt", "ours");
        bool swapped = false;
        setTreeRemovalGapForTesting([&](const fs::path &at, TreeGap gap) {
            if (!swapped && gap == TreeGap::BeforeListing && at == base / "record" / "sub") {
                swapped = true;
                fs::remove_all(base / "record" / "sub");
                makeLink(outside / "stuff", base / "record" / "sub");
            }
        });
        const auto result = removeTree(base / "record", base);
        setTreeRemovalGapForTesting({});
        assert(swapped && "the hook ran in the gap");
        const bool kept = fs::exists(outside / "stuff" / "kept.txt");
        if (!kept) {
            std::cerr << "a folder swapped for a link between the check and the listing was followed\n";
        }
        assert(kept && "what the swapped-in link leads to is not removed");
        assert(result.ok() && !fs::exists(base / "record") && "the rest of the tree, the link as a name, is gone");
        removeTreeBestEffort(root);
        std::cout << "case 11 (removeTree: a folder of the tree swapped for a link before it is listed is removed as the link) OK\n";
    }

    // ---- removeTree(path, root): a folder on the way swapped for a link just before it is opened (#186) ----
    {
        const fs::path root = freshRoot("remove_tree_gap_eloop");
        const fs::path outside = root / "outside";
        fs::create_directories(outside / "victim");
        writeThrough(outside / "victim" / "kept.txt", "the user's own file");
        const fs::path base = root / "base";
        fs::create_directories(base / "door" / "victim");
        writeThrough(base / "door" / "victim" / "ours.txt", "ours");
        bool swapped = false;
        setTreeRemovalGapForTesting([&](const fs::path &at, TreeGap gap) {
            if (!swapped && gap == TreeGap::OnTheWay && at == base / "door") {
                swapped = true;
                fs::remove_all(base / "door");
                makeLink(outside, base / "door");
            }
        });
        const auto result = removeTree(base / "door" / "victim", base);
        setTreeRemovalGapForTesting({});
        assert(swapped && "the hook ran in the gap");
        assert(!result.ok() && result.error == TreeRemovalRefusal::ThroughLink && result.removed == 0);
        assert(result.failedAt == base / "door");
        assert(fs::exists(outside / "victim" / "kept.txt") && "what the link leads to is not removed");
        removeTreeBestEffort(root);
        std::cout << "case 12 (removeTree(path, root): a folder swapped for a link just before it is opened is refused as a link) OK\n";
    }

    // ---- removeTree(path, root): a folder that may be entered but not read still works (#186) ----
    // The old walk reached the folders on the way by path, which needs search (x) and not read (r).
    {
        const fs::path root = freshRoot("remove_tree_search_only");
        if (::geteuid() == 0) {
            std::cout << "case 13 SKIPPED: running as root, which may read every folder (nothing to prove)\n";
        } else {
            fs::create_directories(root / "base" / "record");
            writeThrough(root / "base" / "record" / "a.txt", "a");
            fs::permissions(root / "base", fs::perms::owner_write | fs::perms::owner_exec, fs::perm_options::replace);
            const auto result = removeTree(root / "base" / "record", root / "base");
            fs::permissions(root / "base", fs::perms::owner_all, fs::perm_options::replace);
            if (!result.ok()) {
                std::cerr << "a folder this user may enter but not read: " << result.why() << "\n";
            }
            assert(result.ok() && result.removed == 2 && !fs::exists(root / "base" / "record"));
            std::cout << "case 13 (removeTree(path, root): a root that may be entered but not read still works) OK\n";
        }
        removeTreeBestEffort(root);
    }

    // ---- removeTree(path, root): a folder on the way that may be entered but not read still works (#186) ----
    // Case 13 makes the root search-only; this one a folder in the middle, which the loop opens itself.
    {
        const fs::path root = freshRoot("remove_tree_search_only_on_the_way");
        if (::geteuid() == 0) {
            std::cout << "case 15 SKIPPED: running as root, which may read every folder (nothing to prove)\n";
        } else {
            fs::create_directories(root / "base" / "mid" / "record");
            writeThrough(root / "base" / "mid" / "record" / "a.txt", "a");
            fs::permissions(root / "base" / "mid", fs::perms::owner_write | fs::perms::owner_exec, fs::perm_options::replace);
            const auto result = removeTree(root / "base" / "mid" / "record", root / "base");
            fs::permissions(root / "base" / "mid", fs::perms::owner_all, fs::perm_options::replace);
            if (!result.ok()) {
                std::cerr << "a folder on the way this user may enter but not read: " << result.why() << "\n";
            }
            assert(result.ok() && result.removed == 2 && !fs::exists(root / "base" / "mid" / "record"));
            std::cout << "case 15 (removeTree(path, root): a folder on the way that may be entered but not read still works) OK\n";
        }
        removeTreeBestEffort(root);
    }

    // ---- removeTree(path, root): a tree deeper than the descriptors of the process is told (#186) ----
    {
        const fs::path root = freshRoot("remove_tree_deep_fds");
        fs::path at = root / "base";
        for (int i = 0; i < 60; ++i) {
            at /= "d";
        }
        fs::create_directories(at);
        writeThrough(at / "kept-until-the-end.txt", "x");
        struct rlimit before;
        assert(::getrlimit(RLIMIT_NOFILE, &before) == 0);
        struct rlimit low = before;
        low.rlim_cur = 40;
        assert(::setrlimit(RLIMIT_NOFILE, &low) == 0);
        const auto result = removeTree(root / "base" / "d", root / "base");
        assert(::setrlimit(RLIMIT_NOFILE, &before) == 0);
        if (result.ok()) {
            std::cerr << "a tree 60 levels deep with 40 descriptors was reported removed\n";
        }
        assert(!result.ok() && !result.failedAt.empty() && "a tree deeper than the descriptors is told with its entry");
        assert(fs::exists(at / "kept-until-the-end.txt") && "and what was not reached is still there");
        const auto done = removeTree(root / "base" / "d", root / "base");
        assert(done.ok() && !fs::exists(root / "base" / "d"));
        removeTreeBestEffort(root);
        std::cout << "case 14 (removeTree(path, root): too many levels for the descriptors is told, not half silently) OK\n";
    }

    // ---- removeTree: a path past PATH_MAX is told, not swallowed (#186) ----
    // Here the long tree is the one thing the system cannot name in full, so
    // swallowing every error must not look like success on this platform.
    {
        const fs::path root = freshRoot("remove_tree_too_long");
        const fs::path origin = fs::current_path();
        const std::string name(200, 'd');
        const int depth = 25; // 25 * 201 characters is well past PATH_MAX (4096)
        int made = 0;
        const bool entered = ::chdir(root.c_str()) == 0;
        for (int level = 0; entered && level < depth; ++level) {
            if (::mkdir(name.c_str(), 0755) != 0 || ::chdir(name.c_str()) != 0) {
                break;
            }
            ++made;
        }
        const bool backHome = ::chdir(origin.c_str()) == 0;

        const auto result = removeTree(root);

        // Take the rest down from inside, one short name at a time. This
        // runs before any assert: an assert aborts, and an abort runs no
        // destructor, so a guard object could not keep 25 levels out of
        // the scratch folder.
        if (::chdir(root.c_str()) == 0) {
            for (int level = 0; level < depth; ++level) {
                if (::chdir(name.c_str()) != 0) {
                    break;
                }
            }
            for (int level = 0; level < depth; ++level) {
                if (::chdir("..") != 0) {
                    break;
                }
                ::rmdir(name.c_str());
            }
        }
        const bool backAgain = ::chdir(origin.c_str()) == 0;
        removeTreeBestEffort(root);

        assert(entered && backHome && backAgain);
        assert(made == depth);
        assert(!result.ok());
        assert(!result.failedAt.empty());
        std::cout << "case 8 (removeTree: a path past PATH_MAX is told with the entry) OK\n";
    }
#endif

#if defined(_WIN32)
    // ---- a long share path is \\?\UNC\server\share\..., not \\?\\server\share\... ----
    {
        const std::wstring tail = L"\\" + std::wstring(100, L'a') + L"\\" + std::wstring(100, L'b') + L"\\" + std::wstring(60, L'c') + L"\\t.mp3";
        const fs::path share = fs::path(L"\\\\server\\share" + tail);
        assert(longPathSafe(share).native() == L"\\\\?\\UNC\\server\\share" + tail);
        const fs::path drive = fs::path(L"C:" + tail);
        assert(longPathSafe(drive).native() == L"\\\\?\\C:" + tail);
        const fs::path prefixed = fs::path(L"\\\\?\\UNC\\server\\share" + tail);
        assert(longPathSafe(prefixed).native() == prefixed.native());
        const fs::path shortShare = fs::path(L"\\\\server\\share\\t.mp3");
        assert(longPathSafe(shortShare).native() == shortShare.native());
        std::cout << "case 9 (longPathSafe: a long UNC path gets \\\\?\\UNC\\) OK\n";
    }
#endif

    // ---- the long-path decision and spelling, as text: the same on every platform, so Linux and macOS run it too ----
    {
        const std::wstring tail = L"\\" + std::wstring(100, L'a') + L"\\" + std::wstring(100, L'b') + L"\\" + std::wstring(60, L'c') + L"\\t.mp3";
        // A long share is \\?\UNC\server\share\..., not \\?\\server\share\...
        assert(needsLongPathForm(L"\\\\server\\share" + tail));
        assert(longPathForm(L"\\\\server\\share" + tail) == L"\\\\?\\UNC\\server\\share" + tail);
        // A long drive path gets the plain prefix.
        assert(needsLongPathForm(L"C:" + tail));
        assert(longPathForm(L"C:" + tail) == L"\\\\?\\C:" + tail);
        // Already in the form: left alone, share or drive.
        assert(!needsLongPathForm(L"\\\\?\\UNC\\server\\share" + tail));
        assert(!needsLongPathForm(L"\\\\?\\C:" + tail));
        // Short ones are left alone, and the limit is the one longPathSafe works to (240).
        assert(!needsLongPathForm(L"\\\\server\\share\\t.mp3"));
        assert(!needsLongPathForm(L"C:\\t.mp3"));
        assert(!needsLongPathForm(std::wstring(240, L'x')));
        assert(needsLongPathForm(std::wstring(241, L'x')));
        std::cout << "case 9c (the long-path decision and spelling, as text, on every platform) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
