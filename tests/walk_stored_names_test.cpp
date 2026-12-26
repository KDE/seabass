// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #489: macOS lists an accented name on FAT32 and exFAT decomposed, and the
// stick stores it composed. walkAudioFiles() and walkImportFiles() give the
// stored name, folders included, as callers write it into libraries.
//
// Alone, names are decomposed on the disk and sameEntryForTesting answers for
// macOS. With tests/macos_on_volume.sh --foreign-names on a Mac, they are
// written composed to a real FAT32 or exFAT volume, and macos_foreign_names.py
// makes the names only another computer writes.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/paths/stored_name.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "both_accent_forms.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using infrastructure::cleanup::LinkedRoot;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

const std::string FolderComposed = "Bj\xc3\xb6rk";
const std::string FolderDecomposed = "Bjo\xcc\x88rk";
const std::string NameComposed = "J\xc3\xb3ga";
const std::string NameDecomposed = "Jo\xcc\x81ga";
const std::string TwinComposed = "Caf\xc3\xa9.mp3";
const std::string TwinDecomposed = "Cafe\xcc\x81.mp3";
const std::string PlaceholderComposed = "Cafx.mp3";
const std::string PlaceholderDecomposed = "Cafex.mp3";

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string below(const std::string &path, const fs::path &root)
{
    const std::string start = pathToGenericUtf8(root) + "/";
    return path.compare(0, start.size(), start) == 0 ? path.substr(start.size()) : path;
}

std::multiset<std::string> walked(const fs::path &root)
{
    std::multiset<std::string> names;
    for (const auto &file :
         infrastructure::cleanup::walkAudioFiles(pathToUtf8(root), application::CancellationToken::none(), LinkedRoot::Refuse).files) {
        names.insert(below(file.filePath, root));
        check(file.fileSizeBytes == 5, "its size is read: " + below(file.filePath, root));
    }
    return names;
}

std::string said(const std::multiset<std::string> &names)
{
    std::string out;
    for (const std::string &name : names) {
        out += (out.empty() ? "" : ", ") + name;
    }
    return out;
}

// Accented folders in folders, two files in one of them, and a playlist.
void makeTree(const fs::path &root, const std::string &folder, const std::string &name)
{
    const fs::path deep = root / pathFromUtf8(folder) / "Plain" / pathFromUtf8(folder);
    write(deep / pathFromUtf8(name + ".mp3"), "12345");
    write(deep / "plain.mp3", "12345");
    write(deep / pathFromUtf8(name + ".m3u8"), "#EXTM3U\n");
    write(root / "plain" / "plain.mp3", "12345");
}

const std::string DeepStored = FolderComposed + "/Plain/" + FolderComposed + "/";

void namesAreTheStored(const fs::path &root)
{
    const std::multiset<std::string> expected{DeepStored + NameComposed + ".mp3", DeepStored + "plain.mp3", "plain/plain.mp3"};
    const auto got = walked(root);
    check(got == expected, "files and folders by the stored name: " + said(got));
    const auto lists =
        infrastructure::cleanup::walkImportFiles(pathToUtf8(root), application::CancellationToken::none(), LinkedRoot::Refuse).playlistFiles;
    check(lists.size() == 1 && below(lists[0].filePath, root) == DeepStored + NameComposed + ".m3u8", "a playlist file too");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1) {
        const std::string mode = argc == 3 ? argv[1] : "";
        const fs::path volume = argv[argc - 1];
        const fs::path twins = volume / "twins";
        const fs::path alone = volume / "alone";
        if (mode == "--prepare") {
            write(twins / PlaceholderComposed, "12345");
            write(twins / PlaceholderDecomposed, "12345");
            write(alone / PlaceholderDecomposed, "12345");
        } else if (mode == "--verify") {
            check(read(twins / PlaceholderComposed) == "12345" && read(twins / PlaceholderDecomposed) == "12345"
                      && read(alone / PlaceholderDecomposed) == "12345",
                  "the other computer's files are as they were");
        } else {
            check(infrastructure::listsNamesDecomposed(volume), "the volume is FAT32 or exFAT on a Mac");
            makeTree(volume / "tree", FolderComposed, NameComposed);
            namesAreTheStored(volume / "tree");
            const auto alike = walked(twins);
            check(!alike.empty() && alike.count(TwinDecomposed) == alike.size(), "two names listed alike stay as listed: " + said(alike));
            check(walked(alone).count(TwinComposed) == 0, "a name stored decomposed is not given composed: " + said(walked(alone)));
        }
        return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    const fs::path scratch = testing::scratchRoot() / "walk_stored_names";
    fs::remove_all(scratch);
    makeTree(scratch / "tree", FolderDecomposed, NameDecomposed);
    std::vector<std::string> asked;
    infrastructure::sameEntryForTesting = [&](const fs::path &listed, const fs::path &) {
        asked.push_back(pathToUtf8(listed.filename()));
        return true;
    };
    namesAreTheStored(scratch / "tree");
    asked.clear();
    walked(scratch / "tree");
    check(std::multiset<std::string>(asked.begin(), asked.end())
              == std::multiset<std::string>{FolderDecomposed, FolderDecomposed, NameDecomposed + ".mp3"},
          "each accented folder is asked about once, a plain name never");

    // The composed name opens another entry, or none.
    infrastructure::sameEntryForTesting = [](const fs::path &, const fs::path &) { return false; };
    const std::string deepListed = FolderDecomposed + "/Plain/" + FolderDecomposed + "/";
    auto got = walked(scratch / "tree");
    check(got.count(deepListed + NameDecomposed + ".mp3") == 1 && got.count(deepListed + "plain.mp3") == 1,
          "a name stored decomposed stays as it is: " + said(got));

    // Two that a Mac lists alike: neither is taken for the other, even where
    // the composed name opens the entry.
    infrastructure::sameEntryForTesting = [](const fs::path &, const fs::path &) { return true; };
    if (testing::holdsBothAccentForms(scratch)) {
        write(scratch / "twins" / pathFromUtf8(TwinComposed), "12345");
        write(scratch / "twins" / pathFromUtf8(TwinDecomposed), "12345");
        got = walked(scratch / "twins");
        check(got == std::multiset<std::string>{TwinComposed, TwinDecomposed}, "two names listed alike stay as listed: " + said(got));
    }

    infrastructure::sameEntryForTesting = {};
#if !defined(__APPLE__)
    check(walked(scratch / "tree").count(deepListed + NameDecomposed + ".mp3") == 1, "elsewhere a listed name is the stored one");
#endif
    fs::remove_all(scratch);
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
