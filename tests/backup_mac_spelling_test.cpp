// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #489: a stick backup made on a Mac holds every accented name decomposed
// ("e" + U+0301), although the stick stores it composed (U+00E9): macOS lists
// every name on FAT32 and exFAT decomposed. Such a backup is made here on
// Linux from a folder whose names are decomposed, which gives the same
// archive. Restored onto the stick it was made of, it may neither write a
// second copy of an accented file nor, with Exact, remove the stick's own.

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "RED: " << what << "\n";
    }
}

const std::string Artist = "Beyonc\xC3\xA9";
const std::string Song = "Caf\xC3\xA9.mp3";

std::string decompose(std::string path)
{
    for (const auto &[composed, decomposed] :
         std::map<std::string, std::string>{{"\xC3\xA9", "e\xCC\x81"}, {"\xC3\x89", "E\xCC\x81"}}) {
        for (std::size_t at = path.find(composed); at != std::string::npos; at = path.find(composed, at)) {
            path.replace(at, composed.size(), decomposed);
        }
    }
    return path;
}

// Stick-relative, composed, and what each holds.
std::map<std::string, std::string> music()
{
    return {
        {"Contents/a.mp3", pseudoRandom(5'000, 1)},
        {"Contents/" + Artist + "/" + Song, pseudoRandom(7'000, 2)},
        {"Contents/" + Artist + "/intro.mp3", pseudoRandom(3'000, 3)},
        {"Contents/\xC3\x89lan.mp3", pseudoRandom(4'000, 4)},
    };
}

void writeStick(const fs::path &root, bool decomposed)
{
    std::int64_t time = 1'700'000'000;
    for (const auto &[path, bytes] : music()) {
        writeFile(root / seabass::pathFromUtf8(decomposed ? decompose(path) : path), bytes, ++time);
    }
}

// Every name below `root`, stick-relative.
std::set<std::string> namesBelow(const fs::path &root)
{
    std::set<std::string> names;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        names.insert(seabass::pathToGenericUtf8(it->path().lexically_relative(root)));
    }
    return names;
}

struct MacBackup
{
    fs::path root;
    fs::path archive;
    fs::path target;

    explicit MacBackup(const std::string &name, const std::string &twin = {})
        : root(seabass::testing::scratchRoot() / ("seabass_backup_mac_spelling_" + name)),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "stick")
    {
        fs::remove_all(root);
        const fs::path listed = root / "listed";
        writeStick(listed, true);
        if (!twin.empty()) {
            writeFile(listed / seabass::pathFromUtf8(twin), "the composed twin", 1'600'000'000);
        }
        BackupStickOptions backup;
        backup.stickRoot = listed;
        backup.archivePath = archive;
        backup.stickIdentifier = "uuid";
        backup.stickLabel = "STICK";
        const BackupStickOutcome made = BackupStick::execute(backup);
        if (made.status != BackupOutcomeStatus::Complete) {
            std::cout << "setup: the backup did not complete: " << made.message << "\n";
            std::exit(1);
        }
        fs::create_directories(target);
    }
    ~MacBackup()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    RestoreSummary restore(bool exact) const
    {
        RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = target;
        options.exact = exact;
        return RestoreStickBackup::execute(options);
    }
};

}  // namespace

int main()
{
    // Onto the stick it was made of: every file where it was, and no
    // second copy beside it.
    for (const bool exact : {false, true}) {
        const std::string what = exact ? "exact onto the stick" : "onto the stick";
        MacBackup f(exact ? "exact-onto-stick" : "onto-stick");
        writeStick(f.target, false);
        std::set<std::string> before = namesBelow(f.target);
        const RestoreSummary summary = f.restore(exact);
        check(summary.status == RestoreSummary::Status::Restored, what + ": " + summary.message);
        check(summary.extrasRemoved == 0, what + ": " + std::to_string(summary.extrasRemoved) + " of the stick's own files removed");
        check(namesBelow(f.target) == before, what + ": the stick holds other names than before");
        for (const auto &[path, bytes] : music()) {
            check(readFile(f.target / seabass::pathFromUtf8(path)) == bytes, what + ": " + path + " lost its bytes");
        }
        std::cout << what << " done\n";
    }

    // A stick with both spellings, the second as a restore without Exact
    // left it: an exact restore writes the backup's own spelling, removes
    // neither, and names the one it kept.
    {
        MacBackup f("both-on-stick");
        writeStick(f.target, false);
        const std::string song = "Contents/" + Artist + "/" + Song;
        const std::string other = "Contents/" + Artist + "/" + decompose(Song);
        writeFile(f.target / seabass::pathFromUtf8(other), "a second file", 1'600'000'000);
        const RestoreSummary summary = f.restore(true);
        check(fs::exists(f.target / seabass::pathFromUtf8(song)) && readFile(f.target / seabass::pathFromUtf8(song)) == music().at(song),
              "both on the stick: the composed one was removed or changed");
        check(fs::exists(f.target / seabass::pathFromUtf8(other)), "both on the stick: the decomposed one was removed");
        std::size_t named = 0;
        for (const std::string &warning : summary.warnings) {
            named += warning.find(song) != std::string::npos
                && warning.find("stored differently. Listen to both and delete the one you do not need.") != std::string::npos;
            check(warning.find("--") == std::string::npos && warning.find("\xE2\x80\x94") == std::string::npos,
                  "both on the stick: a warning with a dash: " + warning);
        }
        check(named == 1, "both on the stick: not one warning names the file kept");
        std::cout << "both on the stick done\n";
    }

    // Onto an empty stick nothing is respelled, as before.
    {
        MacBackup f("onto-empty");
        f.restore(false);
        for (const auto &[path, bytes] : music()) {
            check(readFile(f.target / seabass::pathFromUtf8(decompose(path))) == bytes, "onto an empty stick: " + path + " not as the backup holds it");
        }
        std::cout << "onto an empty stick done\n";
    }

    // A backup that holds both spellings, onto a stick with the composed
    // one: each file under its own name, neither over the other.
    {
        const std::string song = "Contents/" + Artist + "/" + Song;
        MacBackup f("twins", song);
        writeStick(f.target, false);
        f.restore(false);
        check(readFile(f.target / seabass::pathFromUtf8(song)) == "the composed twin"
                  && readFile(f.target / seabass::pathFromUtf8(decompose(song))) == music().at(song),
              "twins: a backup holding both spellings does not restore both files");
        std::cout << "twins done\n";
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
