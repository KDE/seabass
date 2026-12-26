// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #486, #487: names a Mac lists and cannot read on a FAT32 or exFAT stick,
// through the seams that stand in for macOS on other systems. Such a name is
// never taken for gone: the backup is incomplete, says so and what to do,
// and an update keeps the copies it already had.

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>

#include "application/path_key.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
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

const std::string LibraryHealth = "then run Library Health if a library lists";

BackupStickOptions backupOf(const fs::path &stick, const fs::path &archive)
{
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid";
    options.stickLabel = "STICK";
    return options;
}

// Every file the backup holds, with what it holds.
std::map<std::string, std::string> held(const fs::path &archive)
{
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    Zip64Reader reader = Zip64Reader::open(file);
    std::map<std::string, std::string> files;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (!entry.isDirectory && !isArchiveMetadataEntry(entry.name)) {
            files[entry.name] = reader.readEntryToString(i);
        }
    }
    return files;
}

std::string listed(const std::map<std::string, std::string> &files)
{
    std::string out;
    for (const auto &[name, bytes] : files) {
        out += (out.empty() ? "" : ", ") + name + "=" + bytes;
    }
    return out;
}

bool saysOnce(const std::vector<std::string> &lines, const std::string &text)
{
    for (const std::string &line : lines) {
        if (line.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

fs::path fresh(const std::string &name)
{
    const fs::path root = seabass::testing::scratchRoot() / ("seabass_backup_mac_names_" + name);
    fs::remove_all(root);
    return root;
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();

    // M1: a name stored as "ê" and a separate dot below, as the Windows
    // Vietnamese keyboard writes it. A Mac lists it as "e", dot below,
    // circumflex, and cannot open it; the path key does not join the two. An
    // update over a Linux backup keeps the copies it had, of the file and
    // of a folder so named with all in it.
    {
        const fs::path root = fresh("m1");
        const fs::path stick = root / "stick";
        const fs::path archive = root / "Seabass Backups" / "STICK.zip";
        const std::string stored = "\xC3\xAA\xCC\xA3";          // U+00EA U+0323
        const std::string onAMac = "e\xCC\xA3\xCC\x82";         // U+0065 U+0323 U+0302
        const std::map<std::string, std::string> files{
            {"Contents/plain.mp3", "plain"},
            {"Contents/" + stored + ".mp3", "song"},
            {"Contents/Vi" + stored + "t/b.mp3", "below"},
        };
        std::int64_t time = 1'700'000'000;
        for (const auto &[path, bytes] : files) {
            writeFile(stick / seabass::pathFromUtf8(path), bytes, ++time);
        }
        const BackupStickOutcome first = BackupStick::execute(backupOf(stick, archive));
        check(first.status == BackupOutcomeStatus::Complete && held(archive) == files,
              "M1: setup: the Linux backup is not whole: " + first.message);
        if (composedPathSpelling(onAMac) == composedPathSpelling(stored)) {
            std::cout << "M1: setup: the path key joins the two spellings, nothing to show\n";
            return 1;
        }
        // The stick as a Mac lists it.
        fs::rename(stick / seabass::pathFromUtf8("Contents/" + stored + ".mp3"), stick / seabass::pathFromUtf8("Contents/" + onAMac + ".mp3"));
        fs::rename(stick / seabass::pathFromUtf8("Contents/Vi" + stored + "t"), stick / seabass::pathFromUtf8("Contents/Vi" + onAMac + "t"));
        sameEntryForTesting = [](const fs::path &, const fs::path &) { return false; };
        walkErrorForTesting = [&](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path.find(onAMac) != std::string::npos ? std::make_error_code(std::errc::no_such_file_or_directory)
                                                                                     : std::error_code();
        };
        const BackupStickOutcome update = BackupStick::execute(backupOf(stick, archive));
        sameEntryForTesting = nullptr;
        walkErrorForTesting = nullptr;
        const std::map<std::string, std::string> now = held(archive);
        check(now == files, "M1: the update dropped a copy: " + listed(now));
        check(update.partOfStickNotRead && update.keptUnseen > 0, "M1: the update does not say it kept the copies: " + update.message);
        check(update.onlyNamesNotRead, "M1: the update does not say a Mac cannot read the names");
        check(saysOnce(update.warnings, LibraryHealth) || saysOnce(update.warnings, "Library Health"),
              "S2: the warning does not say to run Library Health after renaming");
        fs::remove_all(root);
        std::cout << "M1 done\n";
    }

    // M1 in a folder with an accent of its own, "Björk", which a Mac lists
    // decomposed and opens composed: the name it cannot read keeps the only
    // copy the backup has of it (a), and a readable file beside it that
    // changed is in the backup once, as it is now (b).
    {
        const fs::path root = fresh("m1-folder");
        const fs::path stick = root / "stick";
        const fs::path archive = root / "Seabass Backups" / "STICK.zip";
        const std::string folder = "Bj\xC3\xB6rk";
        const std::string folderOnAMac = "Bjo\xCC\x88rk";
        const std::string stored = "\xC3\xAA\xCC\xA3";          // U+00EA U+0323
        const std::string onAMac = "e\xCC\xA3\xCC\x82";         // U+0065 U+0323 U+0302
        const std::string unread = "Contents/" + folder + "/" + stored + ".mp3";
        const std::string changed = "Contents/" + folder + "/a.mp3";
        const std::map<std::string, std::string> files{
            {"Contents/plain.mp3", "plain"},
            {unread, "the only copy"},
            {changed, "old a"},
        };
        std::int64_t time = 1'700'000'000;
        for (const auto &[path, bytes] : files) {
            writeFile(stick / seabass::pathFromUtf8(path), bytes, ++time);
        }
        const BackupStickOutcome first = BackupStick::execute(backupOf(stick, archive));
        check(first.status == BackupOutcomeStatus::Complete && held(archive) == files,
              "M1 folder: setup: the Linux backup is not whole: " + first.message);
        // The stick as a Mac lists it, a.mp3 changed since. Renamed by way of
        // another name: on APFS, which opens either spelling, a rename
        // straight to the other spelling names the same entry.
        const auto respell = [](const fs::path &from, const fs::path &to) {
            const fs::path between = from.parent_path() / "respelling";
            fs::rename(from, between);
            fs::rename(between, to);
        };
        const auto lists = [](const fs::path &folder, const std::string &name) {
            std::error_code ec;
            for (const fs::directory_entry &entry : fs::directory_iterator(folder, ec)) {
                if (seabass::pathToUtf8(entry.path().filename()) == name) {
                    return true;
                }
            }
            return false;
        };
        respell(stick / seabass::pathFromUtf8(unread), stick / seabass::pathFromUtf8("Contents/" + folder + "/" + onAMac + ".mp3"));
        respell(stick / seabass::pathFromUtf8("Contents/" + folder), stick / seabass::pathFromUtf8("Contents/" + folderOnAMac));
        check(lists(stick / "Contents", folderOnAMac) && !lists(stick / "Contents", folder)
                  && lists(stick / seabass::pathFromUtf8("Contents/" + folderOnAMac), onAMac + ".mp3"),
              "M1 folder: setup: the folder and the name in it are not stored decomposed");
        writeFile(stick / seabass::pathFromUtf8("Contents/" + folderOnAMac + "/a.mp3"), "new a, longer", 1'800'000'000);
        // macOS opens the folder by its composed name too: APFS does, and
        // elsewhere a link stands in for that (the walk passes over a link).
        if (!fs::exists(stick / seabass::pathFromUtf8("Contents/" + folder))) {
            fs::create_directory_symlink(folderOnAMac, stick / seabass::pathFromUtf8("Contents/" + folder));
        }
        sameEntryForTesting = [&](const fs::path &, const fs::path &composed) { return seabass::pathToUtf8(composed.filename()) == folder; };
        walkErrorForTesting = [&](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path.find(onAMac) != std::string::npos ? std::make_error_code(std::errc::no_such_file_or_directory)
                                                                                     : std::error_code();
        };
        const BackupStickOutcome update = BackupStick::execute(backupOf(stick, archive));
        sameEntryForTesting = nullptr;
        walkErrorForTesting = nullptr;
        const std::map<std::string, std::string> now = held(archive);
        check(now.count(unread) == 1 && now.at(unread) == "the only copy", "M1 folder (a): the only copy of the name a Mac cannot read was dropped: " + listed(now));
        std::size_t copies = 0;
        for (const auto &[path, bytes] : now) {
            copies += path.ends_with("/a.mp3") ? 1 : 0;
        }
        check(copies == 1 && now.count(changed) == 1 && now.at(changed) == "new a, longer",
              "M1 folder (b): the changed file beside it is not in the backup once, as it is now: " + listed(now));
        check(update.partOfStickNotRead, "M1 folder: the update does not say a part was not read: " + update.message);
        fs::remove_all(root);
        std::cout << "M1 folder done\n";
    }

    // M2: "CAFÉ.mp3" stored composed and "café.mp3" decomposed, and two
    // folders so spelled. A Mac lists two names and, as its drivers ignore
    // case, may open the first by both: then neither is read, and an update
    // keeps the copies it had. If it opens each by its own name, both are
    // backed up.
    {
        const std::map<std::string, std::string> files{
            {"Contents/plain.mp3", "plain"},
            {"Contents/CAF\xC3\x89.mp3", "upper"},
            {"Contents/cafe\xCC\x81.mp3", "lower"},
            {"Contents/BJ\xC3\x96RK/a.mp3", "upper folder"},
            {"Contents/Bjo\xCC\x88rk/b.mp3", "lower folder"},
        };
        const auto stickWith = [&](const fs::path &stick) {
            std::int64_t time = 1'700'000'000;
            for (const auto &[path, bytes] : files) {
                writeFile(stick / seabass::pathFromUtf8(path), bytes, ++time);
            }
        };
        // A disk that keeps the two spellings as one entry (APFS: the
        // second file is written into the first) cannot hold this stick.
        // Only on a Mac is that the disk's way; the image tests check the
        // case on FAT32 and exFAT there. Anywhere else it fails below.
        bool tookBoth = true;
        {
            const fs::path probe = fresh("m2-probe") / "stick";
            stickWith(probe);
            const auto listing = fs::directory_iterator(probe / "Contents");
            const auto entries = std::distance(fs::begin(listing), fs::end(listing));
            for (const auto &[path, bytes] : files) {
                tookBoth = tookBoth && readFile(probe / seabass::pathFromUtf8(path)) == bytes;
            }
            tookBoth = tookBoth && entries == 5;
            fs::remove_all(probe.parent_path());
        }
#if defined(__APPLE__)
        constexpr bool OnAMac = true;
#else
        constexpr bool OnAMac = false;
#endif
        if (OnAMac && !tookBoth) {
            std::cout << "not checked on this disk: M2, as it keeps CAF\xC3\x89.mp3 and caf\xC3\xA9.mp3 as one file; "
                         "backup_names_fat32_test and backup_names_exfat_test check it on a Mac\n";
        }
        for (const bool oneFile : {true, false}) {
            if (OnAMac && !tookBoth) {
                break;
            }
            const std::string what = std::string("M2, the Mac opens ") + (oneFile ? "the first by both names" : "each by its own name");
            const fs::path root = fresh(oneFile ? "m2-one" : "m2-two");
            const fs::path stick = root / "stick";
            stickWith(stick);
            const fs::path update = root / "Seabass Backups" / "update" / "STICK.zip";
            const BackupStickOutcome linux = BackupStick::execute(backupOf(stick, update));
            check(linux.status == BackupOutcomeStatus::Complete && held(update) == files, what + ": setup: the Linux backup is not whole");

            sameEntryForTesting = [oneFile](const fs::path &, const fs::path &) { return oneFile; };
            const fs::path archive = root / "Seabass Backups" / "first" / "STICK.zip";
            const BackupStickOutcome first = BackupStick::execute(backupOf(stick, archive));
            const BackupStickOutcome updated = BackupStick::execute(backupOf(stick, update));
            sameEntryForTesting = nullptr;
            const std::map<std::string, std::string> firstHeld = held(archive);
            const std::map<std::string, std::string> updateHeld = held(update);
            if (oneFile) {
                check(firstHeld == std::map<std::string, std::string>{{"Contents/plain.mp3", "plain"}},
                      what + ": the first backup holds what it could not read: " + listed(firstHeld));
                check(first.partOfStickNotRead && first.onlyNamesNotRead, what + ": the first backup calls itself complete");
                check(updateHeld == files, what + ": the update did not keep its copies: " + listed(updateHeld));
                check(updated.partOfStickNotRead, what + ": the update calls itself complete");
            } else {
                check(first.status == BackupOutcomeStatus::Complete && !first.partOfStickNotRead,
                      what + ": the first backup is not complete: " + first.message);
                std::set<std::string> bytes;
                for (const auto &[name, content] : firstHeld) {
                    bytes.insert(content);
                }
                check(firstHeld.size() == files.size() && bytes.size() == files.size(),
                      what + ": the first backup does not hold each file once: " + listed(firstHeld));
            }
            fs::remove_all(root);
            std::cout << what << " done\n";
        }
    }

    // S3: a folder that lists one name twice outside a Mac, or a plain name
    // on one, is a damaged folder, and is said so; only an accented name a
    // Mac lists twice is one it cannot tell apart.
    {
        const auto twice = [](const std::string &name, bool onAMac) {
            TreeWalk walk;
            for (int i = 0; i < 2; ++i) {
                TreeEntry entry;
                entry.relativePath = name;
                entry.size = 10;
                walk.entries.push_back(entry);
                walk.totalFileBytes += 10;
            }
            leaveOutNamesListedTwice(walk, seabass::testing::scratchRoot(), onAMac);
            return walk;
        };
        const std::string accented = "Contents/Caf\xC3\xA9.mp3";
        for (const auto &[name, onAMac] : std::map<std::string, bool>{{"Contents/x.mp3", true}, {accented, false}}) {
            const std::string what = "S3 " + name + (onAMac ? " on a Mac" : " elsewhere");
            const TreeWalk walk = twice(name, onAMac);
            check(walk.entries.empty() && walk.totalFileBytes == 0 && walk.unreadable.size() == 1, what + ": not left out");
            check(walk.unreadableNames.empty(), what + ": counted as a name a Mac cannot read");
            check(saysOnce(walk.skipped, "the folder lists this name twice, and only one of the two can be read. Check the stick for errors"),
                  what + ": not said as a damaged folder: " + (walk.skipped.empty() ? std::string() : walk.skipped.front()));
            check(!saysOnce(walk.skipped, "Mac"), what + ": says Mac");
        }
        const TreeWalk mac = twice(accented, true);
        check(mac.unreadableNames.count(accented) == 1
                  && saysOnce(mac.skipped, "two names here differ only in accents or capitals, and this Mac cannot tell them apart. Make the "
                                                   "backup on a Windows or Linux computer.")
                  && !saysOnce(mac.skipped, "rename"),
              "S3 an accented name on a Mac: not said as one this Mac cannot tell apart, or it advises a rename");
        std::cout << "S3 done\n";
    }

    // S1, S2: the headline of a backup that a Mac could not read some names
    // of says what became of a stopped restore's database too, and that a
    // renamed file wants Library Health.
    {
        BackupStickOutcome outcome;
        outcome.status = BackupOutcomeStatus::Complete;
        outcome.partOfStickNotRead = true;
        outcome.onlyNamesNotRead = true;
        outcome.placesNotRead = {"Contents/Caf\xC3\xA9.mp3"};
        outcome.unfinishedRestoreReadOnly = "Engine Library/Database2/m.db stood without its log.";
        const std::string headline = notReadHeadline(outcome);
        check(headline.find("This Mac cannot read some names") != std::string::npos, "S1: not the headline for names: " + headline);
        check(headline.find(outcome.unfinishedRestoreReadOnly) != std::string::npos, "S1: the read-only sentence is left out: " + headline);
        check(headline.find("Library Health") != std::string::npos, "S2: the headline does not say Library Health: " + headline);
        check(headline.find("--") == std::string::npos && headline.find("\xE2\x80\x94") == std::string::npos, "the headline has a dash");
        std::cout << "S1 done\n";
    }

    // S4: a folder this Mac lists and cannot open is not there to a call
    // that makes folders, which made a second one beside it. Making a
    // folder on the stick, and copying a track in, refuse it.
    {
        const fs::path root = fresh("s4");
        const fs::path stick = root / "stick";
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", "pdb", 1'700'000'000);
        const fs::path folder = stick / "Contents" / seabass::pathFromUtf8("Bj\xC3\xB6rk");
        seabass::infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return path.lexically_normal() == folder.lexically_normal()
                ? seabass::infrastructure::nameTroubleCode(seabass::infrastructure::NameTrouble::Twins)
                : std::error_code();
        };
        for (const fs::path &stickRoot : {stick, fs::path()}) {
            const std::string what = std::string("S4 making the folder ") + (stickRoot.empty() ? "as a local one" : "on the stick");
            std::error_code ec;
            const bool made = seabass::infrastructure::paths::makeFolderOnStick(folder / "Album", stickRoot, ec);
            check(!made && ec, what + ": made");
            check(!fs::exists(folder), what + ": a second folder was made beside the one this Mac cannot open");
        }
        writeFile(root / "song.mp3", "song", 1'700'000'000);
        const auto copied = seabass::infrastructure::track_import::copyFileVerified(root / "song.mp3", folder / "song.mp3", {});
        check(!copied.copied && !fs::exists(folder), "S4 importing a track: a second folder was made: " + copied.error);
        seabass::infrastructure::doubtAboutNameForTesting = nullptr;
        fs::remove_all(root);
        std::cout << "S4 done\n";
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
