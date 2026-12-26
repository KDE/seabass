// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #489: a stick backup made on a Mac holds every accented name decomposed
// ("e" + U+0301), in the archive and in its manifest, although the stick
// stores it composed (U+00E9): macOS lists every name on FAT32 and exFAT
// decomposed. Such a backup is made here on Linux from a folder whose names
// are decomposed, which gives the same archive and manifest. The stick it
// is restored onto, and the stick it is updated from, hold the composed
// names, as the real one does, and its library names the composed ones.

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>

#include "application/path_key.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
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

// Composed as the stick has them; decompose() gives them as a Mac lists them.
const std::string Artist = "Beyonc\xC3\xA9";    // a folder with an accent
const std::string Song = "Caf\xC3\xA9.mp3";      // a file with an accent, in it
const std::string Plain = "intro.mp3";           // a plain file in it
const std::string Loose = "\xC3\x89lan.mp3";     // a file with an accent in a plain folder
const std::string Ghost = "Bj\xC3\xB6rk";        // a folder with an accent, in the Engine library's own

std::string decompose(std::string path)
{
    for (const auto &[composed, decomposed] : std::map<std::string, std::string>{
             {"\xC3\xA9", "e\xCC\x81"}, {"\xC3\x89", "E\xCC\x81"}, {"\xC3\xB6", "o\xCC\x88"}}) {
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
        {"Contents/" + Artist + "/" + Plain, pseudoRandom(3'000, 3)},
        {"Contents/" + Loose, pseudoRandom(4'000, 4)},
        {"Engine Library/Music/" + Ghost + "/" + Song, pseudoRandom(2'000, 5)},
    };
}

// The library of the stick names the composed spellings, as rekordbox and
// Engine DJ do of a file that opens.
void writeStick(const fs::path &root, bool decomposed)
{
    std::int64_t time = 1'700'000'000;
    for (const auto &[path, bytes] : music()) {
        writeFile(root / seabass::pathFromUtf8(decomposed ? decompose(path) : path), bytes, ++time);
    }
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    createEngineDb(db);
    appendEngineDbRow(db, "../../Contents/" + Artist + "/" + Song);
    appendEngineDbRow(db, "../Music/" + Ghost + "/" + Song);
}

std::set<std::string> namesIn(const fs::path &folder)
{
    std::set<std::string> names;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(folder, ec)) {
        names.insert(seabass::pathToUtf8(entry.path().filename()));
    }
    return names;
}

// Every file of the music once, under the composed spelling, and no
// decomposed name anywhere beside it.
void checkStickSpelling(const fs::path &root, const std::string &what)
{
    for (const auto &[path, bytes] : music()) {
        const fs::path composed = root / seabass::pathFromUtf8(path);
        check(fs::exists(composed) && readFile(composed) == bytes,
              what + ": " + path + " is not where the library looks for it, with its bytes");
    }
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string name = seabass::pathToUtf8(it->path().filename());
        check(composedPathSpelling(name) == name, what + ": a decomposed name was written: " + seabass::pathToGenericUtf8(it->path().lexically_relative(root)));
    }
}

// Every file of the music once, under either spelling, with its bytes.
bool musicIn(const fs::path &root)
{
    for (const auto &[path, bytes] : music()) {
        const fs::path composed = root / seabass::pathFromUtf8(path);
        const fs::path decomposed = root / seabass::pathFromUtf8(decompose(path));
        if (!(fs::exists(composed) && readFile(composed) == bytes) && !(fs::exists(decomposed) && readFile(decomposed) == bytes)) {
            return false;
        }
    }
    return true;
}

BackupManifest manifestOf(const fs::path &archive)
{
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    Zip64Reader reader = Zip64Reader::open(file);
    return *BackupManifest::parse(reader.readEntryToString(*reader.findEntry(ManifestEntryName)));
}

std::set<std::string> manifestPaths(const fs::path &archive)
{
    std::set<std::string> paths;
    for (const ManifestRow &row : manifestOf(archive).rows) {
        paths.insert(row.path);
    }
    return paths;
}

struct MacBackup
{
    fs::path root;
    fs::path macListing;  // the stick as the Mac listed it
    fs::path archive;
    fs::path target;

    explicit MacBackup(const std::string &name)
        : root(seabass::testing::scratchRoot() / ("seabass_backup_mac_spelling_" + name)), macListing(root / "listed"),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "stick")
    {
        fs::remove_all(root);
        writeStick(macListing, true);
        const BackupStickOutcome made = BackupStick::execute(backupOf(macListing));
        if (made.status != BackupOutcomeStatus::Complete) {
            std::cout << "setup: the backup did not complete: " << made.message << "\n";
            std::exit(1);
        }
        const std::string song = decompose("Contents/" + Artist + "/" + Song);
        if (manifestPaths(archive).count(song) == 0) {
            std::cout << "setup: the backup does not hold the decomposed spelling as a Mac's does\n";
            std::exit(1);
        }
        fs::create_directories(target);
    }
    ~MacBackup()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    BackupStickOptions backupOf(const fs::path &stick) const
    {
        BackupStickOptions backup;
        backup.stickRoot = stick;
        backup.archivePath = archive;
        backup.stickIdentifier = "uuid";
        backup.stickLabel = "STICK";
        backup.chunkSize = 1'000;
        return backup;
    }

    RestoreOptions restore(bool exact, const fs::path &onto = {}) const
    {
        RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = onto.empty() ? target : onto;
        options.exact = exact;
        return options;
    }
};

// The result line of a restore that wrote accented names under the stick's
// spelling: says how many, and nothing alarming.
bool saysSpelling(const RestoreSummary &summary, std::size_t files)
{
    const std::string line = spellingSentence(summary);
    return summary.filesUnderStickSpelling == files
        && line == std::to_string(files) + (files == 1 ? " file" : " files")
               + " with accents in the name went under the spelling the drive and its libraries use.";
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders

    // The walk names an entry as the stick stores it and reads it by the
    // name its folder listed: a Mac's walk of a FAT32 or exFAT stick, through
    // the seam that stands in for macOS composing the listed names.
    {
        const fs::path listed = seabass::testing::scratchRoot() / "seabass_backup_mac_spelling_walk";
        fs::remove_all(listed);
        writeStick(listed, true);
        storedNameForTesting = [](const std::string &name) { return composedPathSpelling(name); };
        const TreeWalk walk = walkStickTree(listed, CancellationToken::none());
        storedNameForTesting = nullptr;
        std::map<std::string, std::uint64_t> sizes;
        for (const TreeEntry &entry : walk.entries) {
            sizes[entry.relativePath] = entry.isDirectory ? 0 : entry.size;
        }
        for (const auto &[path, bytes] : music()) {
            check(sizes.count(path) == 1 && sizes.at(path) == bytes.size(), "walk: " + path + " is not named as the stick stores it");
        }
        for (const auto &[path, size] : sizes) {
            check(composedPathSpelling(path) == path, "walk: an entry is named as the folder listed it: " + path);
        }
        check(walk.skipped.empty() && walk.unreadable.empty(), "walk: an entry named as stored could not be looked at");
        fs::remove_all(listed);
        std::cout << "walk done\n";
    }

    // (a) An ordinary restore onto the stick it was made of: every file is
    // there under its own spelling, and stays the only one.
    {
        MacBackup f("onto-stick");
        writeStick(f.target, false);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, "(a) restore onto the stick: " + summary.message);
        check(namesIn(f.target / "Contents") == std::set<std::string>{"a.mp3", Artist, Loose},
              "(a) restore onto the stick: Contents holds decomposed names beside the stick's own");
        check(namesIn(f.target / "Contents" / Artist) == std::set<std::string>{Song, Plain},
              "(a) restore onto the stick: the stick's artist folder holds a second song");
        checkStickSpelling(f.target, "(a) restore onto the stick");
        check(saysSpelling(summary, 4), "(a) restore onto the stick: no line says 4 files went under the stick's spelling");
        std::cout << "(a) restore onto the stick done\n";
    }

    // (a) An ordinary restore onto an empty stick: the files get the
    // spelling the library names.
    {
        MacBackup f("onto-empty");
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, "(a) restore onto an empty stick: " + summary.message);
        checkStickSpelling(f.target, "(a) restore onto an empty stick");
        check(saysSpelling(summary, 4), "(a) restore onto an empty stick: no line says 4 files went under the drive's spelling");
        std::cout << "(a) restore onto an empty stick done\n";
    }

    // (b) An exact restore onto the stick it was made of: the stick's files
    // are the backup's own, never extras. The Engine library's own music
    // folder too.
    {
        MacBackup f("exact-onto-stick");
        writeStick(f.target, false);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(true));
        check(summary.status == RestoreSummary::Status::Restored, "(b) exact restore onto the stick: " + summary.message);
        check(summary.extrasRemoved == 0, "(b) exact restore onto the stick: " + std::to_string(summary.extrasRemoved)
                                              + " of the stick's own files and folders removed as extras");
        checkStickSpelling(f.target, "(b) exact restore onto the stick");
        std::cout << "(b) exact restore onto the stick done\n";
    }

    // (b) A stick that holds a file under both spellings, and a backup that
    // holds one: the other is kept, and named, never removed.
    {
        MacBackup f("exact-both-on-stick");
        writeStick(f.target, false);
        const std::string song = "Contents/" + Artist + "/" + Song;
        writeFile(f.target / seabass::pathFromUtf8("Contents/" + Artist + "/" + decompose(Song)), "a second file", 1'600'000'000);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(true));
        check(fs::exists(f.target / seabass::pathFromUtf8(song)),
              "(b) both spellings on the stick: the composed one was removed as an extra");
        check(fs::exists(f.target / seabass::pathFromUtf8("Contents/" + Artist + "/" + decompose(Song))),
              "(b) both spellings on the stick: the decomposed one was removed");
        bool named = false;
        for (const std::string &warning : summary.warnings) {
            named = named || warning.find(Artist + "/" + Song) != std::string::npos
                || warning.find(Artist + "/" + decompose(Song)) != std::string::npos;
            check(warning.find("--") == std::string::npos && warning.find("\xE2\x80\x94") == std::string::npos,
                  "(b) both spellings on the stick: a warning with a dash: " + warning);
        }
        check(named, "(b) both spellings on the stick: no warning names the file kept");
        std::cout << "(b) both spellings on the stick done\n";
    }

    // (c) That backup updated on Linux from the stick it was made of: each
    // file is backed up once, under the stick's spelling, the backup is
    // complete, and stopped anywhere the backup still holds every file.
    {
        MacBackup f("update");
        writeStick(f.target, false);
        const BackupStickOutcome outcome = BackupStick::execute(f.backupOf(f.target));
        check(outcome.status == BackupOutcomeStatus::Complete, "(c) update: not complete: " + outcome.message);
        const std::set<std::string> rows = manifestPaths(f.archive);
        for (const auto &[path, bytes] : music()) {
            check(rows.count(path) == 1, "(c) update: " + path + " is not in the backup under the stick's spelling");
            check(decompose(path) == path || rows.count(decompose(path)) == 0, "(c) update: " + path + " is in the backup twice");
        }
        for (const std::string &folder : {"Contents/" + Artist, "Engine Library/Music/" + Ghost}) {
            check(rows.count(decompose(folder)) == 0, "(c) update: the folder " + folder + " is in the backup twice");
        }
        std::cout << "(c) update: added " << outcome.added << ", changed " << outcome.changed << ", removed "
                  << outcome.removed << ", carried " << outcome.carried << "\n";
    }
    for (int at = 1;; ++at) {
        MacBackup f("update-stopped");
        writeStick(f.target, false);
        CancellationToken cancel;
        BackupStickOptions update = f.backupOf(f.target);
        update.cancel = cancel;
        int reports = 0;
        update.onProgress = [&](const BackupProgress &progress) {
            if (progress.phase != BackupProgress::Phase::Scanning && ++reports == at) {
                cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(update);
        if (!outcome.pending) {
            check(outcome.status == BackupOutcomeStatus::Complete, "(c) update not stopped: not complete");
            std::cout << "(c) update stopped at each of " << at - 1 << " reports done\n";
            break;
        }
        outcome.pending->keep();
        outcome.pending.reset();
        const fs::path restored = f.root / "restored";
        fs::create_directories(restored);
        RestoreStickBackup::execute(f.restore(false, restored));
        check(musicIn(restored), "(c) update stopped at report " + std::to_string(at) + " and kept: a file is no longer in the backup");
    }

    // (c) An update that could not read the stick's artist folder keeps
    // what the backup holds of it, under the other spelling.
    {
        MacBackup f("update-unread-folder");
        writeStick(f.target, false);
        walkErrorForTesting = [](WalkStep step, const std::string &path) {
            return step == WalkStep::Open && path == "Contents/" + Artist ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.backupOf(f.target));
        walkErrorForTesting = nullptr;
        const std::set<std::string> rows = manifestPaths(f.archive);
        check(outcome.status != BackupOutcomeStatus::Failed, "(c) unread folder: the update failed: " + outcome.message);
        check(rows.count(decompose("Contents/" + Artist + "/" + Song)) + rows.count("Contents/" + Artist + "/" + Song) == 1,
              "(c) unread folder: the song in the folder it could not read was dropped from the backup");
        check(rows.count(decompose("Contents/" + Artist + "/" + Plain)) + rows.count("Contents/" + Artist + "/" + Plain) == 1,
              "(c) unread folder: the plain file in the folder it could not read was dropped from the backup");
    }

    // Real twins: a backup that holds both spellings, made where both are
    // files (#478), restores both.
    {
        MacBackup f("twins");
        const std::string song = "Contents/" + Artist + "/" + Song;
        writeFile(f.macListing / seabass::pathFromUtf8(song), "the composed twin", 1'600'000'000);
        check(BackupStick::execute(f.backupOf(f.macListing)).status == BackupOutcomeStatus::Complete,
              "twins: the backup of both did not complete");
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(true));
        check(summary.status == RestoreSummary::Status::Restored, "twins: " + summary.message);
        check(readFile(f.target / seabass::pathFromUtf8(decompose(song))) == music().at(song)
                  && readFile(f.target / seabass::pathFromUtf8(song)) == "the composed twin",
              "twins: a backup holding both spellings does not restore both files");
        std::cout << "twins done\n";
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
