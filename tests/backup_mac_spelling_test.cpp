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
#include <fstream>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>

#include "application/path_key.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "domain/library_fingerprint.hpp"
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

// What the disk the fake sticks are on keeps apart, and where this runs.
// APFS, a Mac's own disk, stores and lists a name as it was written but opens
// it by either spelling of an accent, and in either case: there a stick with
// a name in both spellings cannot be made, and a name written decomposed is
// also there composed. On a Mac the restore leaves the spelling to macOS,
// which stores every name on FAT32 and exFAT composed (#489). What only that
// changes is checked on Linux and Windows and said here on a Mac; its
// counterpart on a Mac's FAT32 and exFAT is in backup_names_volume_test.
#if defined(__APPLE__)
constexpr bool OnAMac = true;
#else
constexpr bool OnAMac = false;
#endif
bool spellingsApart = true;  // a name written composed is not there decomposed
bool casesApart = true;      // nor in another case
const std::string OneFile = "this disk keeps one file under both spellings of an accent";
const std::string MacSpells = "on a Mac the restore leaves the spelling to macOS";

// False, and says what is not checked and why, where it cannot be.
bool runsHere(bool runs, const std::string &what, const std::string &why)
{
    if (!runs) {
        std::cout << "not checked here: " << what << ": " << why << "\n";
    }
    return runs;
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
    if (!runsHere(spellingsApart && !OnAMac, what + ": no decomposed name written", spellingsApart ? MacSpells : OneFile)) {
        return;
    }
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string name = seabass::pathToUtf8(it->path().filename());
        check(composedPathSpelling(name) == name, what + ": a decomposed name was written: " + seabass::pathToGenericUtf8(it->path().lexically_relative(root)));
    }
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

// A backup of this version says that its names are as stored, in the
// comment at the end of the archive. Taken away, the backup is as one a Mac
// made before #489.
void withoutMark(const fs::path &archive)
{
    std::string bytes;
    {
        std::ifstream in(archive, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::size_t end = bytes.rfind(std::string("PK\x05\x06", 4));
    if (end == std::string::npos || end + 22 > bytes.size()) {
        std::cout << "setup: no end record in " << archive << "\n";
        std::exit(1);
    }
    bytes.resize(end + 22);
    bytes[end + 20] = 0;
    bytes[end + 21] = 0;
    std::ofstream(archive, std::ios::binary | std::ios::trunc) << bytes;
}

// The library a backup reads off the stick, when a test gives one: it says
// which stick a backup is of where the identifiers differ.
std::function<std::string()> stickLibrary;

std::string aLibrary()
{
    std::vector<seabass::domain::Track> tracks;
    for (int i = 0; i < 300; ++i) {
        seabass::domain::Track track;
        track.title = "Track " + std::to_string(i);
        track.artist = "Artist " + std::to_string(i % 7);
        track.durationSeconds = 180.0 + i % 200;
        seabass::domain::CuePoint cue;
        cue.positionMs = 1000.0 * (1 + i % 5);
        track.cues.push_back(cue);
        tracks.push_back(track);
    }
    return seabass::domain::fingerprintLibrary(tracks).serialize();
}

// What a Mac names a FAT32 stick by (measured).
const std::string MacUuid = "6C2A572C-1E19-3122-8FBC-0016B958DFA4";

struct MacBackup
{
    fs::path root;
    fs::path macListing;  // the stick as the Mac listed it
    fs::path archive;
    fs::path target;

    // The stick's identifier in the backup: a Mac's volume UUID unless a
    // test says otherwise. Linux writes "ABCD-1234", Windows "ABCD1234".
    std::string identifier;

    // `made`: the backup a Mac made before #489, one made on Linux of a
    // stick with the composed names, or one made today of a stick whose
    // accented names are all really decomposed. `more` adds to the stick
    // before it.
    enum class Made { OnMac, OnLinux, OfDecomposedStick };
    explicit MacBackup(const std::string &name, Made made = Made::OnMac, const std::function<void(const fs::path &)> &more = {},
                       std::string stickIdentifier = MacUuid)
        : root(seabass::testing::scratchRoot() / ("seabass_backup_mac_spelling_" + name)), macListing(root / "listed"),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "stick"), identifier(std::move(stickIdentifier))
    {
        fs::remove_all(root);
        writeStick(macListing, made != Made::OnLinux);
        if (more) {
            more(macListing);
        }
        const BackupStickOutcome outcome = BackupStick::execute(backupOf(macListing));
        if (outcome.status != BackupOutcomeStatus::Complete) {
            std::cout << "setup: the backup did not complete: " << outcome.message << "\n";
            std::exit(1);
        }
        const std::string song = decompose("Contents/" + Artist + "/" + Song);
        if (made != Made::OnLinux && manifestPaths(archive).count(song) == 0) {
            std::cout << "setup: the backup does not hold the decomposed spelling as a Mac's does\n";
            std::exit(1);
        }
        if (made == Made::OnMac) {
            withoutMark(archive);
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
        backup.stickIdentifier = identifier;
        backup.readLibraryFingerprint = stickLibrary;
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
    if (files == 0) {
        return summary.filesUnderStickSpelling == 0 && line.empty();
    }
    return summary.filesUnderStickSpelling == files
        && line == (files == 1 ? std::string("1 file has accents in the name. Its name is kept the way a stick normally stores it;")
                               : std::to_string(files) + " files have accents in the name. Their names are kept the way a stick "
                                                         "normally stores them;")
                       + " there is nothing to do.";
}

const std::string KeptText = " stored differently. Leave both where they are: your library may use either one.";

// The one warning that names the files kept beside another spelling: how
// many of those there are, the warnings that say it, and none with a dash.
std::size_t keptWarnings(const RestoreSummary &summary, const std::string &what)
{
    std::size_t lines = 0;
    for (const std::string &warning : summary.warnings) {
        lines += warning.find(KeptText) != std::string::npos ? 1 : 0;
        check(warning.find("--") == std::string::npos && warning.find("\xE2\x80\x94") == std::string::npos,
              what + ": a warning with a dash: " + warning);
        check(warning.find("could not tell") == std::string::npos, what + ": a file of the backup called unknown: " + warning);
    }
    return lines;
}

// Every file of the music under the composed spelling, with its bytes.
void checkComposedThere(const fs::path &root, const std::string &what)
{
    for (const auto &[path, bytes] : music()) {
        const fs::path composed = root / seabass::pathFromUtf8(path);
        check(fs::exists(composed) && readFile(composed) == bytes,
              what + ": " + path + " is not where the library looks for it, with its bytes");
    }
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    spellingsApart = keepsApart(Song, decompose(Song));
    casesApart = keepsApart("a.mp3", "A.mp3");
    std::cout << "the scratch disk keeps two spellings apart: " << spellingsApart << ", two cases: " << casesApart << "\n";

    // The walk names an entry as the stick stores it and reads it by the
    // name its folder listed: a Mac's walk of a FAT32 or exFAT stick, through
    // the seam that stands in for macOS composing the listed names.
    {
        const fs::path listed = seabass::testing::scratchRoot() / "seabass_backup_mac_spelling_walk";
        fs::remove_all(listed);
        writeStick(listed, true);
        sameEntryForTesting = [](const fs::path &, const fs::path &) { return true; };
        const TreeWalk walk = walkStickTree(listed, CancellationToken::none());
        sameEntryForTesting = nullptr;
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
        check(namesIn(f.target / "Contents" / seabass::pathFromUtf8(Artist)) == std::set<std::string>{Song, Plain},
              "(a) restore onto the stick: the stick's artist folder holds a second song");
        checkStickSpelling(f.target, "(a) restore onto the stick");
        check(saysSpelling(summary, 0), "(a) restore onto the stick: nothing was written, yet a line says " + spellingSentence(summary));
        std::cout << "(a) restore onto the stick done\n";
    }

    // (a) An ordinary restore onto an empty stick: the files get the
    // spelling the library names.
    {
        MacBackup f("onto-empty");
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, "(a) restore onto an empty stick: " + summary.message);
        checkStickSpelling(f.target, "(a) restore onto an empty stick");
        // A Mac leaves the spelling to macOS, and counts none.
        const std::size_t respelled = OnAMac ? 0 : 4;
        check(saysSpelling(summary, respelled),
              "(a) restore onto an empty stick: no line says " + std::to_string(respelled) + " files are under the stick's spelling");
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

    // (b), M2: a stick that holds a file under both spellings, as every
    // restore of an old Mac backup without Exact left it, the library's own
    // one damaged. The composed one gets the backup's bytes, the other is
    // kept as it is, and named.
    for (const bool exact : {true, false}) {
        const std::string what = std::string("(b) both spellings on the stick") + (exact ? ", exact" : "");
        if (!runsHere(spellingsApart && !OnAMac, what, spellingsApart ? MacSpells : OneFile)) {
            continue;
        }
        MacBackup f(exact ? "exact-both-on-stick" : "both-on-stick");
        writeStick(f.target, false);
        const std::string song = "Contents/" + Artist + "/" + Song;
        const fs::path other = f.target / seabass::pathFromUtf8("Contents/" + Artist + "/" + decompose(Song));
        writeFile(f.target / seabass::pathFromUtf8(song), "damaged", 1'600'000'000);
        writeFile(other, "a second file", 1'600'000'000);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(exact));
        checkComposedThere(f.target, what);
        check(fs::exists(other) && readFile(other) == "a second file", what + ": the decomposed one was removed or written over");
        check(keptWarnings(summary, what) == 1, what + ": not one warning names the file kept");
        bool named = false;
        for (const std::string &warning : summary.warnings) {
            named = named || (warning.find(KeptText) != std::string::npos && warning.find(Artist + "/" + decompose(Song)) != std::string::npos);
        }
        check(named, what + ": the warning does not name the file kept");
        std::cout << what << " done\n";
    }

    // M2: a stick the old Exact left with the decomposed copies alone. The
    // restore puts every file back where the library looks, keeps the
    // copies, and names them once.
    for (const bool exact : {false, true}) {
        const std::string what = std::string("(b) only the decomposed copies on the stick") + (exact ? ", exact" : "");
        MacBackup f(exact ? "exact-only-decomposed" : "only-decomposed");
        writeStick(f.target, true);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(exact));
        checkComposedThere(f.target, what);
        check(fs::exists(f.target / seabass::pathFromUtf8(decompose("Contents/" + Loose))), what + ": a decomposed copy was removed");
        if (runsHere(spellingsApart && !OnAMac, what + ": the copies named", spellingsApart ? MacSpells : OneFile)) {
            check(keptWarnings(summary, what) == 1, what + ": not one warning names the copies kept");
        }
        std::cout << what << " done\n";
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
    // files (#478), restores both. A Mac refuses them where their bytes
    // differ (A3-S1).
    if (runsHere(spellingsApart && !OnAMac, "twins", spellingsApart ? "a Mac keeps one of two spellings, and refuses two files of different bytes" : OneFile)) {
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
        // S3: and again onto the stick that now has both: both are the
        // backup's own, neither unknown.
        const RestoreSummary again = RestoreStickBackup::execute(f.restore(true));
        check(again.status == RestoreSummary::Status::Restored && again.warnings.empty(),
              "twins: restored again, a file of the backup is called unknown: " + (again.warnings.empty() ? again.message : again.warnings.front()));
        check(readFile(f.target / seabass::pathFromUtf8(decompose(song))) == music().at(song)
                  && readFile(f.target / seabass::pathFromUtf8(song)) == "the composed twin",
              "twins: restored again, a file is gone or changed");
        std::cout << "twins done\n";
    }


    // M1: a backup made on Linux of a stick that holds a name really
    // decomposed, restored onto an empty stick: that name as it is, as the
    // stick's library names it.
    const std::string Real = decompose("Contents/R\xC3\xA9" "el.mp3");
    {
        MacBackup f("linux-onto-empty", MacBackup::Made::OnLinux,
                    [&](const fs::path &stick) { writeFile(stick / seabass::pathFromUtf8(Real), "stored decomposed", 1'650'000'000); });
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, "M1 Linux backup onto an empty stick: " + summary.message);
        check(fs::exists(f.target / seabass::pathFromUtf8(Real)) && readFile(f.target / seabass::pathFromUtf8(Real)) == "stored decomposed",
              "M1 Linux backup onto an empty stick: the decomposed name was renamed");
        if (runsHere(spellingsApart, "M1 Linux backup onto an empty stick: not written composed", OneFile)) {
            check(!fs::exists(f.target / seabass::pathFromUtf8(composedPathSpelling(Real))),
                  "M1 Linux backup onto an empty stick: the decomposed name was written composed");
        }
        check(summary.filesUnderStickSpelling == 0 && spellingSentence(summary).empty(),
              "M1 Linux backup onto an empty stick: a line says files went under another spelling");
        std::cout << "M1 Linux backup onto an empty stick done\n";
    }

    // M1: Clone keeps every name as the source stick stores it, decomposed
    // ones too, though the backup looks like an old Mac one.
    {
        MacBackup f("clone-decomposed");
        CloneStickOptions clone;
        clone.backup = f.backupOf(f.macListing);
        clone.targetRoot = f.target;
        const CloneStickOutcome cloned = CloneStick::execute(clone);
        // Its little library has no covers table, which the clone says.
        check((cloned.status == CloneStickOutcome::Status::Cloned || cloned.status == CloneStickOutcome::Status::ClonedWithProblems)
                  && cloned.restore.writeErrors.empty() && cloned.restore.rejected.empty(),
              "M1 clone: status " + std::to_string(static_cast<int>(cloned.status)) + " " + cloned.restore.message);
        for (const auto &[path, bytes] : music()) {
            const fs::path stored = f.target / seabass::pathFromUtf8(decompose(path));
            check(fs::exists(stored) && readFile(stored) == bytes, "M1 clone: " + path + " is not on the clone as the source stores it");
            check(!spellingsApart || decompose(path) == path || !fs::exists(f.target / seabass::pathFromUtf8(path)),
                  "M1 clone: " + path + " was written composed");
        }
        runsHere(spellingsApart, "M1 clone: not written composed", OneFile);
        std::cout << "M1 clone done\n";
    }

    // M3: the first update of an old Mac backup, with one accented file that
    // cannot be read whole now, keeps the backup's whole copy of it.
    for (const bool readOnly : {false, true}) {
        const std::string what = std::string("M3 unreadable on the first update") + (readOnly ? ", read-only stick" : "");
        MacBackup f(readOnly ? "unreadable-read-only" : "unreadable");
        writeStick(f.target, false);
        BackupStickOptions update = f.backupOf(f.target);
        update.sourceReadOnly = readOnly;
        const std::string song = "Contents/" + Artist + "/" + Song;
        update.readLimitForTesting = [&song](const std::string &file) {
            return file == song ? std::optional<std::uint64_t>(100) : std::nullopt;
        };
        const BackupStickOutcome outcome = BackupStick::execute(update);
        check(outcome.status != BackupOutcomeStatus::Failed, what + ": " + outcome.message);
        check(outcome.keptOld == 1, what + ": kept " + std::to_string(outcome.keptOld) + " old copies, not 1");
        const fs::path restored = f.root / "restored";
        fs::create_directories(restored);
        RestoreStickBackup::execute(f.restore(false, restored));
        check(musicIn(restored), what + ": the backup lost its whole copy of a file");
        std::cout << what << " done\n";
    }

    // M4: the walk composes pairs only, as our table does, never one
    // character into another; and only when the composed name opens the
    // entry the folder listed.
    {
        const fs::path listed = seabass::testing::scratchRoot() / "seabass_backup_mac_spelling_walk_signs";
        fs::remove_all(listed);
        const std::string angstrom = "Contents/\xE2\x84\xAB.mp3";              // U+212B
        const std::string ohm = "Contents/\xE2\x84\xA6.mp3";                   // U+2126
        const std::string ideograph = "Contents/\xEF\xA8\x99.mp3";             // U+FA19
        const std::string korean = "Contents/\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB.mp3";  // U+D55C decomposed
        const std::string refused = decompose("Contents/" + Loose);            // composed, it opens another entry
        for (const std::string &name : {angstrom, ohm, ideograph, korean, refused}) {
            writeFile(listed / seabass::pathFromUtf8(name), name, 1'650'000'000);
        }
        sameEntryForTesting = [&](const fs::path &, const fs::path &composed) {
            return seabass::pathToUtf8(composed.filename()) != Loose;
        };
        const TreeWalk walk = walkStickTree(listed, CancellationToken::none());
        sameEntryForTesting = nullptr;
        std::set<std::string> names;
        for (const TreeEntry &entry : walk.entries) {
            names.insert(entry.relativePath);
        }
        for (const std::string &name : {angstrom, ohm, ideograph, std::string("Contents/\xED\x95\x9C.mp3"), refused}) {
            check(names.count(name) == 1, "M4 walk: not named " + name);
        }
        check(walk.skipped.empty(), "M4 walk: an entry was left out");
        fs::remove_all(listed);
        std::cout << "M4 walk done\n";
    }

    // S1: a backup that holds a name composed and in another case
    // decomposed, onto an empty stick: each file under its own name.
    if (runsHere(spellingsApart && casesApart, "S1", "this disk keeps one file under two names that differ in case and accent storage")) {
        const std::string upper = "Contents/CAF\xC3\x89.mp3";
        const std::string lower = decompose("Contents/caf\xC3\xA9.mp3");
        MacBackup f("case-and-accent", MacBackup::Made::OnLinux, [&](const fs::path &stick) {
            writeFile(stick / seabass::pathFromUtf8(upper), "upper", 1'650'000'000);
            writeFile(stick / seabass::pathFromUtf8(lower), "lower", 1'650'000'000);
        });
        RestoreStickBackup::execute(f.restore(false));
        check(readFile(f.target / seabass::pathFromUtf8(upper)) == "upper" && fs::exists(f.target / seabass::pathFromUtf8(lower))
                  && readFile(f.target / seabass::pathFromUtf8(lower)) == "lower",
              "S1: a file of two names that differ in case and accent storage was not restored under its own name");
        std::cout << "S1 done\n";
    }

    // S2: an exact restore keeps a file that differs from one of the backup
    // in accent storage and case.
    if (runsHere(spellingsApart && casesApart, "S2", "this disk keeps one file under two names that differ in case and accent storage")) {
        MacBackup f("case-extra");
        writeStick(f.target, false);
        const fs::path folder = f.target / seabass::pathFromUtf8("Contents/" + Artist);
        fs::remove(folder / seabass::pathFromUtf8(Song));
        writeFile(folder / seabass::pathFromUtf8("CAF\xC3\x89.mp3"), "upper", 1'650'000'000);
        writeFile(folder / seabass::pathFromUtf8(decompose("caf\xC3\xA9.mp3")), "lower", 1'650'000'000);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(true));
        check(fs::exists(folder / seabass::pathFromUtf8("CAF\xC3\x89.mp3")) && fs::exists(folder / seabass::pathFromUtf8(decompose("caf\xC3\xA9.mp3"))),
              "S2: an exact restore removed a name that differs from the backup's in case and accent storage");
        checkComposedThere(f.target, "S2");
        keptWarnings(summary, "S2");
        std::cout << "S2 done\n";
    }

    // S4: an update over an old Mac backup that lists the artist folder only
    // in part holds each of its files once.
    {
        MacBackup f("listed-in-part");
        writeStick(f.target, false);
        int listings = 0;
        walkErrorForTesting = [&](WalkStep step, const std::string &path) {
            return step == WalkStep::List && path.rfind("Contents/" + Artist, 0) == 0 && ++listings == 2
                       ? std::make_error_code(std::errc::io_error)
                       : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.backupOf(f.target));
        walkErrorForTesting = nullptr;
        check(listings >= 2, "S4: the folder was not listed in part");
        check(outcome.status != BackupOutcomeStatus::Failed, "S4: " + outcome.message);
        const std::set<std::string> rows = manifestPaths(f.archive);
        for (const auto &[path, bytes] : music()) {
            check(rows.count(path) + (decompose(path) == path ? 0 : rows.count(decompose(path))) == 1,
                  "S4: " + path + " is not in the backup once");
        }
        std::cout << "S4 done\n";
    }

    // S5: a database with its log below an accented folder is restored.
    {
        const std::string db = "Contents/" + Artist + "/lib/x.db";
        MacBackup f("db-below-accent", MacBackup::Made::OnMac, [&](const fs::path &stick) {
            createEngineDb(stick / seabass::pathFromUtf8(decompose(db)));
            writeFile(stick / seabass::pathFromUtf8(decompose(db) + "-journal"), std::string(600, '\0'), 1'650'000'000);
        });
        if (manifestPaths(f.archive).count(decompose(db) + "-journal") == 0) {
            check(false, "S5: setup: the backup holds no log of the database");
        }
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.writeErrors.empty(), "S5: " + (summary.writeErrors.empty() ? std::string() : summary.writeErrors.front()));
        check(fs::exists(f.target / seabass::pathFromUtf8(db)), "S5: the database below an accented folder was not restored");
        std::cout << "S5 done\n";
    }

    // A-M1: a backup made today of a stick whose accented names are all
    // really decomposed says its names are as stored: restored onto an
    // empty stick and onto its own, every name stays as the stick has it.
    for (const bool ontoOwn : {false, true}) {
        const std::string what = std::string("A-M1 decomposed stick onto ") + (ontoOwn ? "its own" : "an empty stick");
        MacBackup f(ontoOwn ? "decomposed-own" : "decomposed-empty", MacBackup::Made::OfDecomposedStick);
        if (ontoOwn) {
            writeStick(f.target, true);
        }
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, what + ": " + summary.message);
        for (const auto &[path, bytes] : music()) {
            const fs::path stored = f.target / seabass::pathFromUtf8(decompose(path));
            check(fs::exists(stored) && readFile(stored) == bytes, what + ": " + path + " is not there as the stick stores it");
            check(!spellingsApart || decompose(path) == path || !fs::exists(f.target / seabass::pathFromUtf8(path)),
                  what + ": " + path + " was written composed");
        }
        check(summary.filesUnderStickSpelling == 0 && spellingSentence(summary).empty(), what + ": a line says files went under another spelling");
        runsHere(spellingsApart, what + ": not written composed", OneFile);
        std::cout << what << " done\n";
    }

    // A-M1: compacting such a backup keeps it saying so.
    {
        MacBackup f("decomposed-compacted", MacBackup::Made::OfDecomposedStick);
        writeFile(f.macListing / "Contents" / "a.mp3", pseudoRandom(5'000, 9), 1'800'000'000);
        const BackupStickOutcome updated = BackupStick::execute(f.backupOf(f.macListing));
        check(updated.status == BackupOutcomeStatus::Complete, "A-M1 compacted: the update: " + updated.message);
        CompactStickBackupOptions compact;
        compact.archivePath = f.archive;
        compact.freeSpaceMarginBytes = 0;
        const CompactionOutcome compacted = CompactStickBackup::execute(compact);
        check(compacted.status == CompactionOutcome::Status::Compacted, "A-M1 compacted: " + compacted.message);
        RestoreStickBackup::execute(f.restore(false));
        for (const auto &[path, bytes] : music()) {
            check(!spellingsApart || decompose(path) == path || !fs::exists(f.target / seabass::pathFromUtf8(path)),
                  "A-M1 compacted: " + path + " was written composed");
        }
        runsHere(spellingsApart, "A-M1 compacted: not written composed", OneFile);
        std::cout << "A-M1 compacted done\n";
    }

    // A-S1: the first update of an old Mac backup that could not read one
    // accented file keeps its decomposed copy beside the new composed
    // names; restored onto an empty stick, each name is judged by itself.
    {
        MacBackup f("half-and-half");
        writeStick(f.target, false);
        const std::string fresh = "Contents/" + Artist + "/D\xC3\xA9j\xC3\xA0.mp3";
        writeFile(f.target / seabass::pathFromUtf8(fresh), "new song", 1'800'000'000);
        walkErrorForTesting = [](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path == "Contents/" + Loose ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.backupOf(f.target));
        walkErrorForTesting = nullptr;
        check(outcome.status != BackupOutcomeStatus::Failed && manifestPaths(f.archive).count(decompose("Contents/" + Loose)) == 1,
              "A-S1: setup: the update did not keep the old copy: " + outcome.message);
        const fs::path restored = f.root / "restored";
        fs::create_directories(restored);
        RestoreStickBackup::execute(f.restore(false, restored));
        checkComposedThere(restored, "A-S1");
        check(readFile(restored / seabass::pathFromUtf8(fresh)) == "new song", "A-S1: the new song is not under its name");
        std::cout << "A-S1 done\n";
    }

    // A3-M1: a backup that 1.0 made complete on Linux or Windows, of a
    // stick with composed names and an album really stored decomposed,
    // has its names as stored: restored onto an empty stick, the album
    // keeps its spelling. One a Mac made goes name by name.
    const std::string album = decompose("Contents/Bj\xC3\xB6rk/J\xC3\xB3ga.mp3");
    for (const std::string &identifier : {std::string("ABCD-1234"), std::string("ABCD1234"), MacUuid}) {
        const bool byName = identifier == MacUuid;
        const std::string what = "A3-M1 1.0's backup with the identifier " + identifier;
        MacBackup f("ident-" + identifier, MacBackup::Made::OnLinux,
                    [&](const fs::path &stick) { writeFile(stick / seabass::pathFromUtf8(album), "album", 1'600'000'000); }, identifier);
        withoutMark(f.archive);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        check(summary.status == RestoreSummary::Status::Restored, what + ": " + summary.message);
        checkComposedThere(f.target, what);
        check(readFile(f.target / seabass::pathFromUtf8(album)) == "album"
                  || readFile(f.target / seabass::pathFromUtf8(composedPathSpelling(album))) == "album",
              what + ": the album is not there");
        if (runsHere(spellingsApart && !OnAMac, what + ": the album's spelling", spellingsApart ? MacSpells : OneFile)) {
            const bool asStored = fs::exists(f.target / seabass::pathFromUtf8(album));
            const bool composed = fs::exists(f.target / seabass::pathFromUtf8(composedPathSpelling(album)));
            check(byName ? composed && !asStored : asStored && !composed,
                  what + (byName ? ": the album was not judged by its name" : ": the album was not written as stored"));
        }
        check(saysSpelling(summary, byName && !OnAMac ? 1 : 0), what + ": the line says " + spellingSentence(summary));
        std::cout << what << " done\n";
    }

    // A4-S1: a backup 1.0 made on Linux or Windows in one run that could
    // not read every file has its names as stored all the same: no Mac ran
    // before it. With an earlier run, it still goes name by name.
    for (const bool firstRun : {true, false}) {
        const std::string what = std::string("A4-S1 1.0's incomplete backup on Linux, ") + (firstRun ? "its first run" : "an update");
        MacBackup f(firstRun ? "incomplete-first" : "incomplete-update", MacBackup::Made::OnLinux,
                    [&](const fs::path &stick) {
                        writeFile(stick / seabass::pathFromUtf8(album), "album", 1'600'000'000);
                        writeFile(stick / "Contents" / "unread.mp3", "unread", 1'600'000'000);
                    },
                    "ABCD-1234");
        if (firstRun) {
            fs::remove(f.archive);
        }
        walkErrorForTesting = [](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path == "Contents/unread.mp3" ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.backupOf(f.macListing));
        walkErrorForTesting = nullptr;
        withoutMark(f.archive);
        const BackupManifest manifest = manifestOf(f.archive);
        check(outcome.status != BackupOutcomeStatus::Failed && manifest.status != BackupStatus::Complete
                  && manifest.generations.size() == (firstRun ? 1u : 2u),
              what + ": setup: not an incomplete backup of " + (firstRun ? "one run" : "two runs") + ": " + outcome.message);
        RestoreStickBackup::execute(f.restore(false));
        check(readFile(f.target / seabass::pathFromUtf8(album)) == "album"
                  || readFile(f.target / seabass::pathFromUtf8(composedPathSpelling(album))) == "album",
              what + ": the album is not there");
        if (runsHere(spellingsApart && !OnAMac, what + ": the album's spelling", spellingsApart ? MacSpells : OneFile)) {
            const bool asStored = fs::exists(f.target / seabass::pathFromUtf8(album));
            const bool composed = fs::exists(f.target / seabass::pathFromUtf8(composedPathSpelling(album)));
            check(firstRun ? asStored && !composed : composed && !asStored,
                  what + (firstRun ? ": the album was not written as stored" : ": the album was not judged by its name"));
        }
        std::cout << what << " done\n";
    }

    // A3-M2: an update of a marked backup that cannot look into one
    // folder with a decomposed name keeps the mark: its rows are as stored.
    {
        MacBackup f("marked-unread-folder", MacBackup::Made::OfDecomposedStick);
        const std::string folder = decompose("Contents/" + Artist);
        writeFile(f.macListing / "Contents" / "a.mp3", pseudoRandom(5'000, 9), 1'800'000'000);
        walkErrorForTesting = [&](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path == folder ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const BackupStickOutcome updated = BackupStick::execute(f.backupOf(f.macListing));
        walkErrorForTesting = nullptr;
        check(updated.status != BackupOutcomeStatus::Failed && manifestPaths(f.archive).count(decompose("Contents/" + Artist + "/" + Song)) == 1,
              "A3-M2: setup: the update did not keep the folder's rows: " + updated.message);
        RestoreStickBackup::execute(f.restore(false));
        for (const auto &[path, bytes] : music()) {
            check(!spellingsApart || decompose(path) == path || !fs::exists(f.target / seabass::pathFromUtf8(path)),
                  "A3-M2: " + path + " was written composed");
        }
        runsHere(spellingsApart, "A3-M2: not written composed", OneFile);
        std::cout << "A3-M2 done\n";
    }

    // A3-M1: A-S1's backup, made by a Mac before and updated on Linux
    // without reading every file, still goes name by name.
    {
        stickLibrary = aLibrary;  // the same stick, as its library says
        MacBackup f("half-and-half-linux");
        writeStick(f.target, false);
        f.identifier = "ABCD-1234";
        BackupStickOptions onLinux = f.backupOf(f.target);
        onLinux.legacyStickIdentifier = MacUuid;  // may be this stick's: the library decides
        walkErrorForTesting = [](WalkStep step, const std::string &path) {
            return step == WalkStep::Look && path == "Contents/" + Loose ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(onLinux);
        walkErrorForTesting = nullptr;
        stickLibrary = nullptr;
        check(outcome.status != BackupOutcomeStatus::Failed && manifestPaths(f.archive).count(decompose("Contents/" + Loose)) == 1,
              "A3-M1 half and half on Linux: setup: the update did not keep the old copy: " + outcome.message);
        const fs::path restored = f.root / "restored";
        fs::create_directories(restored);
        RestoreStickBackup::execute(f.restore(false, restored));
        checkComposedThere(restored, "A3-M1 half and half on Linux");
        std::cout << "A3-M1 half and half on Linux done\n";
    }

    // A3-S1: a backup made where 1.0 restored a Mac's backup holds every
    // accented song and folder twice, as composed and decomposed. On a
    // Mac, the same song twice is written once; only two files of one
    // name whose content differs are refused. Folders never are: a file in
    // one of the two alone is written.
    if (runsHere(spellingsApart, "A3-S1", OneFile)) {
        const std::string differs = "Contents/" + Artist + "/" + Song;
        const std::string alone = decompose("Contents/" + Artist) + "/alone.mp3";
        MacBackup f("twice-on-a-mac", MacBackup::Made::OnLinux, [&](const fs::path &stick) {
            for (const auto &[path, bytes] : music()) {
                if (decompose(path) != path) {
                    writeFile(stick / seabass::pathFromUtf8(decompose(path)), path == differs ? "another song" : bytes, 1'650'000'000);
                }
            }
            writeFile(stick / seabass::pathFromUtf8(alone), "alone", 1'650'000'000);
        });
        keepsTwoSpellingsAsOneForTesting = true;
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore(false));
        keepsTwoSpellingsAsOneForTesting = false;
        std::set<std::string> refused;
        for (const auto &[name, reason] : summary.rejected) {
            refused.insert(name);
            check(reason == "the backup holds two names here that differ only in accents or capitals, and this Mac can keep "
                            "only one. Restore on a Windows or Linux computer",
                  "A3-S1: refused as " + reason);
        }
        check(refused == std::set<std::string>{differs, decompose(differs)},
              "A3-S1: refused " + std::to_string(refused.size()) + " entries, not the two of " + differs);
        for (const auto &[path, bytes] : music()) {
            if (path == differs) {
                continue;
            }
            const fs::path composed = f.target / seabass::pathFromUtf8(path);
            const fs::path decomposed = f.target / seabass::pathFromUtf8(decompose(path));
            const int there = (fs::exists(composed) && readFile(composed) == bytes) + (decompose(path) != path && fs::exists(decomposed) && readFile(decomposed) == bytes);
            check(there == 1, "A3-S1: " + path + " is written " + std::to_string(there) + " times, not once");
        }
        check(readFile(f.target / seabass::pathFromUtf8(alone)) == "alone", "A3-S1: the file in one of the two folders alone was not written");
        std::cout << "A3-S1 done\n";
    }

    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
