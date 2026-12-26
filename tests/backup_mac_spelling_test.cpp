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

// What the disk the fake sticks are on keeps apart. APFS, a Mac's own disk,
// stores and lists a name as it was written but opens it by either spelling
// of an accent, and in either case: there a stick or a backup with a name in
// both spellings, or in two cases, cannot be made. Those checks run on Linux
// and Windows; on a Mac the test says each one it does not check.
bool spellingsApart = true;  // a name written composed is not there decomposed
bool casesApart = true;      // nor in another case
const std::string OneFile = "this disk keeps one file under both spellings of an accent";
const std::string OneCase = "this disk keeps one file under two names that differ in case and accent storage";

// False, and says what is not checked and why, where it cannot be.
bool runsHere(bool runs, const std::string &what, const std::string &why)
{
    if (!runs) {
        std::cout << "not checked here: " << what << ": " << why << "\n";
    }
    return runs;
}

// Whether a disk keeps two names apart: one written, the other not there.
bool keepsApart(const std::string &one, const std::string &other)
{
    const fs::path folder = seabass::testing::scratchRoot() / "seabass_backup_mac_spelling_probe";
    fs::remove_all(folder);
    writeFile(folder / seabass::pathFromUtf8(one), "probe", 1'700'000'000);
    const bool apart = !fs::exists(folder / seabass::pathFromUtf8(other));
    fs::remove_all(folder);
    return apart;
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

    // `more`: files beside the music, by stick-relative path, and what each holds.
    explicit MacBackup(const std::string &name, const std::map<std::string, std::string> &more = {})
        : root(seabass::testing::scratchRoot() / ("seabass_backup_mac_spelling_" + name)),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "stick")
    {
        fs::remove_all(root);
        const fs::path listed = root / "listed";
        writeStick(listed, true);
        for (const auto &[path, bytes] : more) {
            writeFile(listed / seabass::pathFromUtf8(path), bytes, 1'600'000'000);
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
    spellingsApart = keepsApart(Song, decompose(Song));
    casesApart = keepsApart("a.mp3", "A.mp3");
    std::cout << "the scratch disk keeps two spellings apart: " << spellingsApart << ", two cases: " << casesApart << "\n";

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
    if (runsHere(spellingsApart, "both on the stick", OneFile)) {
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
                && warning.find("stored differently. Leave both where they are: your library may use either one.") != std::string::npos;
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
    if (runsHere(spellingsApart, "twins", OneFile)) {
        const std::string song = "Contents/" + Artist + "/" + Song;
        MacBackup f("twins", {{song, "the composed twin"}});
        writeStick(f.target, false);
        f.restore(false);
        check(readFile(f.target / seabass::pathFromUtf8(song)) == "the composed twin"
                  && readFile(f.target / seabass::pathFromUtf8(decompose(song))) == music().at(song),
              "twins: a backup holding both spellings does not restore both files");
        std::cout << "twins done\n";
    }

    // A backup that holds a name composed and in another case decomposed,
    // two songs, onto an exFAT stick with only the first: there the composed
    // spelling of the second opens the first, which a file of that name
    // stands in for here. The second song goes under its own name, and
    // never over the first.
    if (runsHere(spellingsApart && casesApart, "case and accent", OneCase)) {
        const std::string upper = "Contents/CAF\xC3\x89.mp3";
        const std::string lower = "Contents/caf\xC3\xA9.mp3";
        MacBackup f("case-and-accent", {{upper, "upper"}, {decompose(lower), "lower"}});
        writeStick(f.target, false);
        writeFile(f.target / seabass::pathFromUtf8(upper), "upper", 1'600'000'000);
        writeFile(f.target / seabass::pathFromUtf8(lower), "upper", 1'600'000'000);  // CAFÉ.mp3, as exFAT opens it
        f.restore(false);
        check(readFile(f.target / seabass::pathFromUtf8(lower)) == "upper",
              "case and accent: the second song was written over the first");
        check(fs::exists(f.target / seabass::pathFromUtf8(decompose(lower)))
                  && readFile(f.target / seabass::pathFromUtf8(decompose(lower))) == "lower",
              "case and accent: the second song is not under its own name");
        std::cout << "case and accent done\n";
    }

    // An exact restore keeps a file that differs from one of the backup in
    // accent storage and case. (A stick cannot hold it beside the song's
    // composed spelling: exFAT and FAT32 take the two for one name.)
    if (runsHere(casesApart, "case extra", OneCase)) {
        MacBackup f("case-extra");
        writeStick(f.target, false);
        const fs::path folder = f.target / seabass::pathFromUtf8("Contents/" + Artist);
        fs::remove(folder / seabass::pathFromUtf8(Song));
        writeFile(folder / seabass::pathFromUtf8("CAF\xC3\x89.mp3"), "upper", 1'600'000'000);
        f.restore(true);
        check(fs::exists(folder / seabass::pathFromUtf8("CAF\xC3\x89.mp3")),
              "case extra: an exact restore removed a name that differs from the backup's in case and accent storage");
        std::cout << "case extra done\n";
    }

    // #478 on a Mac: a backup that holds both files of almost one name,
    // onto an empty stick and onto one with the first, refuses both, and
    // never writes one over the other.
    for (const bool withFirst : {false, true}) {
        const std::string what = std::string("both in the backup, on a Mac, onto ") + (withFirst ? "the first" : "an empty stick");
        if (!runsHere(spellingsApart, what, OneFile)) {
            continue;
        }
        const std::string song = "Contents/" + Artist + "/" + Song;
        MacBackup f(withFirst ? "twins-mac-first" : "twins-mac-empty", {{song, "the composed twin"}});
        if (withFirst) {
            writeFile(f.target / seabass::pathFromUtf8(song), "the stick's own", 1'600'000'000);
        }
        keepsTwoSpellingsAsOneForTesting = true;
        const RestoreSummary summary = f.restore(false);
        keepsTwoSpellingsAsOneForTesting = false;
        std::size_t refused = 0;
        for (const auto &[name, reason] : summary.rejected) {
            refused += (name == song || name == decompose(song)) && reason.find("the backup holds two names here that differ only in how an accent is stored, and this Mac can keep only one. Restore on a Windows or Linux computer") != std::string::npos;
        }
        check(refused == 2, what + ": " + std::to_string(refused) + " of the two refused, and said why");
        check(summary.status != RestoreSummary::Status::Restored, what + ": says Restored");
        check(!fs::exists(f.target / seabass::pathFromUtf8(decompose(song))), what + ": the decomposed one was written");
        check(withFirst ? readFile(f.target / seabass::pathFromUtf8(song)) == "the stick's own" : !fs::exists(f.target / seabass::pathFromUtf8(song)),
              what + ": the stick's file was written over");
        std::cout << what << " done\n";
    }

    // B3-M1: a backup made where 1.0 restored a Mac's backup holds every
    // accented song and folder twice. On a Mac, the same song twice is
    // written once; only two files of one name whose content differs are
    // refused. Folders never are.
    if (runsHere(spellingsApart, "B3-M1", OneFile)) {
        const std::string differs = "Contents/" + Artist + "/" + Song;
        std::map<std::string, std::string> composedToo;
        for (const auto &[path, bytes] : music()) {
            if (decompose(path) != path) {
                composedToo[path] = path == differs ? "another song" : bytes;
            }
        }
        MacBackup f("twice-on-a-mac", composedToo);
        keepsTwoSpellingsAsOneForTesting = true;
        const RestoreSummary summary = f.restore(false);
        keepsTwoSpellingsAsOneForTesting = false;
        std::set<std::string> refused;
        for (const auto &[name, reason] : summary.rejected) {
            refused.insert(name);
        }
        check(refused == std::set<std::string>{differs, decompose(differs)},
              "B3-M1: refused " + std::to_string(refused.size()) + " entries, not the two of " + differs);
        for (const auto &[path, bytes] : music()) {
            if (path == differs) {
                continue;
            }
            const fs::path composed = f.target / seabass::pathFromUtf8(path);
            const fs::path decomposed = f.target / seabass::pathFromUtf8(decompose(path));
            const int there = (fs::exists(composed) && readFile(composed) == bytes)
                              + (decompose(path) != path && fs::exists(decomposed) && readFile(decomposed) == bytes);
            check(there == 1, "B3-M1: " + path + " is written " + std::to_string(there) + " times, not once");
        }
        std::cout << "B3-M1 done\n";
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
