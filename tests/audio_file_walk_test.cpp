// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/long_paths.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using seabass::application::CancellationToken;
using seabass::infrastructure::cleanup::isAudioExtension;
using seabass::infrastructure::cleanup::LinkedRoot;
using seabass::infrastructure::cleanup::walkAudioFiles;
using seabass::infrastructure::cleanup::walkImportFiles;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &p, const std::string &data = "x")
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << data;
}

bool found(const seabass::infrastructure::cleanup::AudioFileWalkResult &r, const fs::path &p)
{
    const std::string want = seabass::pathToGenericUtf8(p);
    for (const auto &f : r.files) {
        if (f.filePath == want) {
            return true;
        }
    }
    return false;
}

}  // namespace

int main()
{
    // Case 1: the extension list is closed, and closed in the safe
    // direction -- everything it admits becomes a deletion candidate.
    {
        assert(isAudioExtension("/a/b.mp3"));
        assert(isAudioExtension("/a/b.M4A"));      // case-insensitive
        assert(isAudioExtension("/a/b.FLAC"));
        assert(!isAudioExtension("/a/b.txt"));
        assert(!isAudioExtension("/a/b.pdb"));     // a rekordbox database
        assert(!isAudioExtension("/a/b.mp3.bak")); // only the real extension counts
        assert(!isAudioExtension("/a/b"));         // no extension at all
        assert(!isAudioExtension("/a.mp3/b"));     // a dot in a DIRECTORY name is not one
        std::cout << "case 1 (audio extensions, closed list) OK\n";
    }

    fs::path root = seabass::testing::scratchRoot() / "seabass_audio_file_walk_test";
    fs::remove_all(root);
    // On such a disk the cases with a link leave the link out and say so.
    const bool noLinks = seabass::testing::diskHoldsNoLinks(root.parent_path());

    // Case 2: a real nested tree. Audio at several depths is found with
    // its size; non-audio is ignored entirely.
    {
        writeFile(root / "Contents" / "Artist" / "Album" / "01_track.mp3", "0123456789");
        writeFile(root / "Contents" / "Artist" / "Album" / "02_track.m4a", "01234");
        writeFile(root / "Contents" / "Other" / "deep" / "deeper" / "03_track.MP3", "012");
        writeFile(root / "Contents" / "Artist" / "cover.jpg", "not audio");
        writeFile(root / "Contents" / "notes.txt", "not audio");

        auto result = walkAudioFiles(seabass::pathToGenericUtf8(root / "Contents"), CancellationToken());
        assert(!result.incomplete);
        assert(result.files.size() == 3);
        assert(found(result, root / "Contents" / "Artist" / "Album" / "01_track.mp3"));
        assert(found(result, root / "Contents" / "Artist" / "Album" / "02_track.m4a"));
        assert(found(result, root / "Contents" / "Other" / "deep" / "deeper" / "03_track.MP3"));
        for (const auto &f : result.files) {
            assert(f.fileSizeBytes > 0);  // a real stat, not a placeholder
        }
        assert(result.directoriesVisited >= 5);
        std::cout << "case 2 (nested tree, sizes read, non-audio ignored) OK\n";
    }

    // Case 3: a missing root is reported as incomplete rather than as an
    // empty stick -- "nothing here" and "could not look" must not be the
    // same answer when the next step is proposing deletions.
    {
        auto result = walkAudioFiles(seabass::pathToGenericUtf8(root / "does-not-exist"), CancellationToken());
        assert(result.files.empty());
        assert(result.incomplete);

        auto empty = walkAudioFiles(std::string(), CancellationToken());
        assert(empty.files.empty());
        std::cout << "case 3 (missing root -> incomplete, not empty) OK\n";
    }

    // Case 4: links are neither followed nor reported. A link's target
    // can sit outside the stick, and nothing should offer to delete a
    // file it reached by leaving.
    //
    // The folder link is made by linkFolder(), a junction on Windows,
    // which any user may make. A junction names only a folder, so the file
    // link is a symbolic link made by linkFile(), which on Windows calls
    // CreateSymbolicLinkW itself (MinGW's std::filesystem makes none) and
    // needs Developer Mode or the symbolic link right there. Either link
    // that cannot be made fails the test.
    if (noLinks) {
        std::cout << "case 4 (links neither followed nor reported) NOT CHECKED here: this disk holds no links\n";
    } else {
        fs::path outside = root / "outside";
        writeFile(outside / "elsewhere.mp3", "0123456789");
        const std::string notLinked = seabass::testing::linkFolder(outside, root / "Contents" / "linked-dir");
        const std::string notLinkedFile =
            seabass::testing::linkFile(outside / "elsewhere.mp3", root / "Contents" / "linked.mp3");
        for (const std::string &why : {notLinked, notLinkedFile}) {
            if (!why.empty()) {
                std::cerr << why << "\n";
            }
        }
        assert(notLinked.empty() && notLinkedFile.empty() && "a check that cannot make its link has checked nothing");

        auto result = walkAudioFiles(seabass::pathToGenericUtf8(root / "Contents"), CancellationToken());
        assert(!found(result, root / "Contents" / "linked-dir" / "elsewhere.mp3"));
        assert(!found(result, root / "Contents" / "linked.mp3"));
        assert(result.files.size() == 3);  // the same three as case 2
        const std::string notUnlinked = seabass::testing::unlinkFolder(root / "Contents" / "linked-dir");
        assert(notUnlinked.empty());
        std::cout << "case 4 (links neither followed nor reported) OK\n";
    }

    // Case 5: cancellation propagates out rather than returning a
    // half-walk that a caller could mistake for the whole stick.
    {
        CancellationToken cancel;
        cancel.cancel();
        bool threw = false;
        try {
            walkAudioFiles(seabass::pathToGenericUtf8(root / "Contents"), cancel);
        } catch (const seabass::application::OperationCancelled &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 5 (cancellation throws, never a partial list) OK\n";
    }

    // Case 6: the root itself a link (or on Windows a junction) to a
    // folder elsewhere (#179). DirectoryReader opens a link handed to it
    // as its root, so a stick whose Contents is a link to the music folder
    // on the computer had every file there named as if it were on the
    // stick. Refused: nothing listed, incomplete, and why. A walk that
    // only reads (the folders offered for import) may still follow it.
    if (noLinks) {
        std::cout << "case 6 (a linked root) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path stick = root / "linked-stick";
        const fs::path music = root / "music";
        writeFile(music / "Album" / "original.flac", "the user's own file");
        fs::create_directories(stick);
        const std::string notLinked = seabass::testing::linkFolder(music, stick / "Contents");
        if (!notLinked.empty()) {
            std::cerr << notLinked << "\n";
        }
        assert(notLinked.empty() && "a check that cannot make its link has checked nothing");

        auto refused = walkAudioFiles(seabass::pathToGenericUtf8(stick / "Contents"), CancellationToken());
        assert(refused.files.empty());
        assert(refused.incomplete);
        assert(refused.rootIsLink);

        auto followed =
            walkAudioFiles(seabass::pathToGenericUtf8(stick / "Contents"), CancellationToken(), LinkedRoot::Follow);
        assert(followed.files.size() == 1);
        assert(!followed.rootIsLink);

        // A folder below the root that is a link is not walked either.
        // This cannot fail on a shipped build: the walk already skipped a
        // symlink by symlink_status, and MSVC's library already reported
        // a junction as neither a folder nor a file. It pins the builds
        // where only folderKind() tells: MinGW, whose library sees no
        // links on Windows, and cloud placeholder folders.
        writeFile(stick / "Real" / "own.mp3", "on the stick");
        const std::string notLinkedBelow = seabass::testing::linkFolder(music, stick / "Real" / "Linked");
        assert(notLinkedBelow.empty());
        auto below = walkAudioFiles(seabass::pathToGenericUtf8(stick / "Real"), CancellationToken());
        assert(!below.rootIsLink);
        assert(below.files.size() == 1 && found(below, stick / "Real" / "own.mp3"));

        const std::string notUnlinked = seabass::testing::unlinkFolder(stick / "Contents");
        const std::string notUnlinkedBelow = seabass::testing::unlinkFolder(stick / "Real" / "Linked");
        assert(notUnlinked.empty() && notUnlinkedBelow.empty());
        std::ifstream in(music / "Album" / "original.flac", std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(bytes == "the user's own file");
        std::cout << "case 6 (a linked root is refused and says so; Follow reads through it) OK\n";
    }

    // Case 7: the import's walk is the same walk with a second list: the
    // playlist files. Links are neither followed nor reported there either.
    {
        fs::path tree = root / "import";
        writeFile(tree / "a" / "one.mp3", "123");
        writeFile(tree / "a" / "list.m3u8", "one.mp3\n");
        writeFile(tree / "b" / "deep" / "set.XSPF", "<playlist/>");
        writeFile(tree / "b" / "old.pls", "[playlist]");
        writeFile(tree / "b" / "notes.txt", "no");
        writeFile(root / "import-outside" / "far.m3u", "x");
        writeFile(root / "import-outside" / "far.mp3", "x");
        std::string dirWhy;
        std::string fileWhy;
        if (noLinks) {
            std::cout << "case 7: its links NOT CHECKED here: this disk holds no links\n";
        } else {
            dirWhy = seabass::testing::linkFolder(root / "import-outside", tree / "linked-dir");
            fileWhy = seabass::testing::linkFile(root / "import-outside" / "far.m3u", tree / "linked.m3u");
        }
        assert(dirWhy.empty() && fileWhy.empty() && "a check that cannot make its link has checked nothing");

        const auto r = walkImportFiles(seabass::pathToGenericUtf8(tree), CancellationToken());
        assert(!r.tree.incomplete);
        assert(r.tree.files.size() == 1 && found(r.tree, tree / "a" / "one.mp3"));
        assert(r.playlistFiles.size() == 3);
        const auto listed = [&](const fs::path &p) {
            for (const auto &f : r.playlistFiles) {
                if (f.filePath == seabass::pathToGenericUtf8(p)) {
                    return f.fileSizeBytes > 0;
                }
            }
            return false;
        };
        assert(listed(tree / "a" / "list.m3u8"));
        assert(listed(tree / "b" / "deep" / "set.XSPF"));
        assert(listed(tree / "b" / "old.pls"));
        assert(!listed(tree / "linked.m3u"));
        assert(!listed(tree / "linked-dir" / "far.m3u"));
        // The audio-only walk still sees no playlist file as audio.
        assert(walkAudioFiles(seabass::pathToGenericUtf8(tree), CancellationToken()).files.size() == 1);
        assert(r.tree.linksLeftOut == (noLinks ? 0 : 2));
        assert(noLinks || seabass::testing::unlinkFolder(tree / "linked-dir").empty());
        std::cout << "case 7 (import walk: audio + playlist files, links neither followed nor reported) OK\n";
    }

    // Case 8: the folder player lists Opus files (#458), and only it: the
    // shared list also decides what Clean Up may delete, and has none.
    {
        const fs::path tree = root / "opus";
        writeFile(tree / "one.mp3");
        writeFile(tree / "deep" / "Two.OPUS");
        writeFile(tree / "three.txt");
        const std::string at = seabass::pathToGenericUtf8(tree);
        const auto player = walkImportFiles(at, CancellationToken(), LinkedRoot::Follow, {".opus"});
        assert(player.tree.files.size() == 2);
        assert(found(player.tree, tree / "deep" / "Two.OPUS"));
        assert(player.tree.linksLeftOut == 0);

        assert(!isAudioExtension("Two.opus"));
        assert(walkAudioFiles(at, CancellationToken()).files.size() == 1);
        assert(walkImportFiles(at, CancellationToken()).tree.files.size() == 1);

        // What a cloud service keeps: left out as a link is, but for a
        // caller that only reads; a link stays left out there too.
        const fs::path cloud = root / "cloud";
        writeFile(cloud / "here.mp3", "0123");
        writeFile(cloud / "online.mp3", "0123");
        writeFile(cloud / "online folder" / "in it.mp3", "0123");
        if (noLinks) {
            std::cout << "case 8: its link NOT CHECKED here: this disk holds no links\n";
        } else {
            assert(seabass::testing::linkFolder(cloud / "online folder", cloud / "linked").empty());
        }
        const int links = noLinks ? 0 : 1;
        seabass::infrastructure::cloudEntriesForTesting() = [](const fs::path &path) {
            return path.filename() == "online.mp3" || path.filename() == "online folder";
        };
        const std::string inCloud = seabass::pathToGenericUtf8(cloud);
        const auto asEver = walkImportFiles(inCloud, CancellationToken()).tree;
        assert(asEver.files.size() == 1 && found(asEver, cloud / "here.mp3") && asEver.linksLeftOut == 2 + links);
        assert(walkAudioFiles(inCloud, CancellationToken()).files.size() == 1);
        const auto listed = walkImportFiles(inCloud, CancellationToken(), LinkedRoot::Follow, {},
                                            seabass::infrastructure::cleanup::CloudEntries::List).tree;
        seabass::infrastructure::cloudEntriesForTesting() = nullptr;
        assert(listed.files.size() == 3 && listed.linksLeftOut == links && !listed.incomplete);
        assert(found(listed, cloud / "online.mp3") && found(listed, cloud / "online folder" / "in it.mp3"));
        assert(noLinks || seabass::testing::unlinkFolder(cloud / "linked").empty());
        std::cout << "case 8 (Opus for the caller that asks for it, never in the shared list) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all audio_file_walk_test cases passed\n";
    return 0;
}
