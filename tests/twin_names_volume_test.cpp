// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Two files in one folder whose names differ only in how the accent is stored
// (#478), as another computer can write them and a Mac cannot: run by
// tests/macos_on_volume.sh --foreign-names on an exFAT or FAT32 image of its
// own. A is stored composed, B decomposed; each has its own bytes. Removing or
// renaming one must never take the other: both spellings are refused, and so
// is what Free Up Space or a restore would do to them.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"

using namespace seabass;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

const std::string Composed = "Caf\xc3\xa9.mp3";
const std::string Decomposed = "Cafe\xcc\x81.mp3";
// What the two are created as, and are again under --verify.
const std::string PlaceholderA = "Cafx.mp3";
const std::string PlaceholderB = "Cafex.mp3";
// A in capitals: "CAF\xc3\x89.mp3", beside the lowercase B.
const std::string Capitals = "CAF\xc3\x89.mp3";
const std::string PlaceholderCapitals = "Cazx.mp3";
// An accented name that no folder holds: "\xc3\x9c" "ber.mp3".
const std::string Missing = "\xc3\x9c" "ber.mp3";

enum class Act {
    Remove,
    Move,   // renamed away
    Onto,   // another file renamed over it
    FreeUpSpace,
    // The same four for Missing, beside the two.
    RemoveMissing,
    MoveMissing,
    OntoMissing,
    FreeUpSpaceMissing,
};

struct Case
{
    const char *folder;
    bool hasA;
    bool hasB;
    bool aFirst;  // the order in the folder's directory entries
    bool askA;    // the spelling asked for
    Act act;
    bool folders = false;   // A and B are folders, each with a file in it
    bool capitals = false;  // A is stored in capitals
};

const Case Cases[] = {
    {"rm_a_after_a", true, true, true, true, Act::Remove},
    {"rm_a_after_b", true, true, false, true, Act::Remove},
    {"rm_b_after_a", true, true, true, false, Act::Remove},
    {"rm_b_after_b", true, true, false, false, Act::Remove},
    {"mv_a_after_a", true, true, true, true, Act::Move},
    {"mv_a_after_b", true, true, false, true, Act::Move},
    {"mv_b_after_a", true, true, true, false, Act::Move},
    {"mv_b_after_b", true, true, false, false, Act::Move},
    {"onto_a", true, true, true, true, Act::Onto},
    {"onto_b", true, true, true, false, Act::Onto},
    {"free_a", true, true, true, true, Act::FreeUpSpace},
    {"free_b", true, true, true, false, Act::FreeUpSpace},
    {"folder_a", true, true, true, true, Act::Remove, true},
    {"folder_b", true, true, true, false, Act::Remove, true},
    {"capitals_b", true, true, true, false, Act::Remove, false, true},
    {"only_b_rm_a", false, true, true, true, Act::Remove},
    {"only_b_mv_a", false, true, true, true, Act::Move},
    {"only_b_rm_b", false, true, true, false, Act::Remove},
    {"only_b_free_a", false, true, true, true, Act::FreeUpSpace},
    {"only_b_folder", false, true, true, false, Act::Remove, true},
    {"only_a_rm_b", true, false, true, false, Act::Remove},
    {"missing_rm", true, true, true, true, Act::RemoveMissing},
    {"missing_from", true, true, true, true, Act::MoveMissing},
    {"missing_to", true, true, true, true, Act::OntoMissing},
    {"missing_free", true, true, true, true, Act::FreeUpSpaceMissing},
    // Below a Korean folder, which is listed decomposed.
    {"\xed\x95\x9c/rm_b", true, true, true, false, Act::Remove},
};

void write(const fs::path &file, const std::string &bytes)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return "gone";
    }
    return {std::istreambuf_iterator<char>(in), {}};
}

// The file that stands for A or B, as `name` spells it.
fs::path fileAt(const Case &c, const fs::path &folder, const std::string &name)
{
    const fs::path entry = folder / pathFromUtf8(name);
    return c.folders ? entry / "in.mp3" : entry;
}

std::string nameOfA(const Case &c)
{
    return c.capitals ? PlaceholderCapitals : PlaceholderA;
}

const char *const StickMark = ".test-this-is-the-stick";

void prepare(const fs::path &volume)
{
    for (const Case &c : Cases) {
        const fs::path folder = volume / c.folder;
        fs::create_directories(folder);
        for (const bool a : {c.aFirst, !c.aFirst}) {
            if (a ? !c.hasA : !c.hasB) {
                continue;
            }
            const fs::path file = fileAt(c, folder, a ? nameOfA(c) : PlaceholderB);
            fs::create_directories(file.parent_path());
            write(file, a ? "A's bytes" : "B's bytes");
        }
        if (c.act == Act::Onto || c.act == Act::OntoMissing) {
            write(folder / "plain.mp3", "plain");
        }
    }
    const fs::path music = volume / "restore" / "Contents";
    fs::create_directories(music);
    write(volume / "restore" / StickMark, "x");
    write(music / PlaceholderA, "A's bytes");
    write(music / PlaceholderB, "B's bytes");
}

std::string freeUpSpace(const Case &c, const fs::path &folder, const fs::path &asked)
{
    infrastructure::cleanup::PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = pathToUtf8(asked);
    // The list is on the stick, as in Seabass: a file that is not there counts
    // as gone only while the stick is in, and the list says that it is (#501).
    const fs::path list = infrastructure::paths::stickPendingDeletions(folder);
    fs::create_directories(list.parent_path());
    infrastructure::cleanup::PendingDeletionManifest manifest(pathToUtf8(list));
    manifest.append(entry);
    const auto outcomes = infrastructure::cleanup::applyPendingDeletions({entry}, pathToUtf8(folder), manifest);
    if (outcomes.size() != 1) {
        return "no outcome";
    }
    using Status = infrastructure::cleanup::PendingDeletionOutcome::Status;
    switch (outcomes[0].status) {
    case Status::Deleted:
        return "done";
    case Status::AlreadyAbsent:
        return "already gone";
    default:
        return "failed: " + outcomes[0].failureReason;
    }
}

// A backup holding one file under the decomposed spelling, restored onto the
// stick that holds both.
void restoreOverTwins(const fs::path &volume, std::ofstream &results)
{
    const fs::path source = testing::scratchRoot() / "restore-source";
    const fs::path archive = testing::scratchRoot() / "Seabass Backups" / "STICK.zip";
    fs::create_directories(source / "Contents");
    fs::create_directories(source / "PIONEER" / "rekordbox");
    write(source / "PIONEER" / "rekordbox" / "export.pdb", "pdb");
    write(source / "Contents" / pathFromUtf8(Decomposed), "from the backup");
    write(source / "Contents" / pathFromUtf8(Missing), "new on the stick");
    application::BackupStickOptions backup;
    backup.stickRoot = source;
    backup.archivePath = archive;
    backup.stickIdentifier = "uuid";
    backup.stickLabel = "STICK";
    expect(application::BackupStick::execute(backup).status == application::BackupOutcomeStatus::Complete,
           "restore: the backup is made");

    infrastructure::paths::setStickRootRuleForTesting(
        [](const fs::path &folder) { return fs::exists(folder / StickMark); });
    application::RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = volume / "restore";
    options.targetIsStick = true;
    options.exact = true;
    const auto summary = application::RestoreStickBackup::execute(options);
    std::cout << "restore says: " << summary.extrasRemoved << " removed; " << summary.message << std::endl;
    for (const std::string &error : summary.writeErrors) {
        std::cout << "  error: " << error << std::endl;
    }
    for (const std::string &warning : summary.warnings) {
        std::cout << "  warning: " << warning << std::endl;
    }
    infrastructure::paths::setStickRootRuleForTesting(nullptr);
    results << "restore\t" << summary.writeErrors.size() << " write errors\t" << summary.extrasRemoved << '\n';
}

void run(const fs::path &volume)
{
    std::ofstream results(volume / "results.txt");
    for (const Case &c : Cases) {
        const fs::path folder = volume / c.folder;
        const std::string spelling = c.askA ? (c.capitals ? Capitals : Composed) : Decomposed;
        const fs::path asked = fileAt(c, folder, spelling);
        // Whose row a catalog's path is: with both there it cannot be told,
        // and with A alone either spelling is A (#479).
        if (c.hasA) {
            const std::string ofA = pathToUtf8(fileAt(c, folder, c.capitals ? Capitals : Composed));
            const std::string ofB = pathToUtf8(fileAt(c, folder, Decomposed));
            infrastructure::paths::FolderNames folders;
            const std::optional<bool> told = c.hasB ? std::nullopt : std::optional<bool>(true);
            expect(infrastructure::paths::sameFileOnStick(ofA, ofB, folders) == told
                       && infrastructure::paths::isRowOfFile(ofA, ofB, folders) == told
                       && application::SyncLibraries::sameFileOnDisk(ofA, ofB) == std::optional<bool>(!c.hasB),
                   std::string(c.folder) + ": the rows of " + (c.hasB ? "the two are not taken for each other's" : "A are its own"));
        }
        // What every place that removes, repairs or copies by a library's path
        // asks (#477): no name in doubt is missing, and one that is missing is.
        {
            using infrastructure::NameTrouble;
            infrastructure::NameListings listings;
            infrastructure::paths::FolderNames folders;
            const std::error_code wanted = !c.hasB ? std::error_code()
                : infrastructure::nameTroubleCode(c.hasA ? NameTrouble::Twins : NameTrouble::Unopenable);
            const std::error_code trouble = infrastructure::nameTroubleAt(pathToUtf8(asked), &listings);
            const bool looksGone = infrastructure::lookAt(asked).notThere();
            const auto gone = infrastructure::paths::isItGone(pathToUtf8(asked), pathToUtf8(volume), folders);
            using Answer = infrastructure::paths::IsItGone::Answer;
            expect(trouble == wanted && gone.answer == (looksGone ? Answer::CannotTell : Answer::There),
                   std::string(c.folder) + ": the name is " + (trouble ? trouble.message() : std::string("no trouble"))
                       + ", and the file is not gone: " + gone.why);
            const std::string absent = pathToUtf8(folder / pathFromUtf8(Missing));
            expect(!infrastructure::nameTroubleAt(absent, &listings)
                       && infrastructure::paths::isItGone(absent, pathToUtf8(volume), folders).answer == Answer::Gone,
                   std::string(c.folder) + ": a missing name beside it is missing");
        }
        // The product looks before it writes.
        std::string seen = infrastructure::lookAt(asked).isFile() ? "seen" : "not seen";
        if (c.hasA && c.hasB) {
            std::error_code ec;
            const bool one = fs::equivalent(fileAt(c, folder, Composed), fileAt(c, folder, Decomposed), ec);
            seen += ec ? ", " + ec.message() : one ? ", both spellings one file" : ", two files";
        }
        std::string said;
        if (c.act == Act::Move || c.act == Act::Onto) {
            std::error_code ec;
            if (c.act == Act::Move) {
                infrastructure::renameEntry(asked, folder / "moved.mp3", ec);
            } else {
                infrastructure::renameEntry(folder / "plain.mp3", asked, ec);
            }
            said = ec ? "failed: " + ec.message() : "done";
        } else if (c.act == Act::FreeUpSpace) {
            said = freeUpSpace(c, folder, asked);
        } else if (c.act == Act::FreeUpSpaceMissing) {
            said = freeUpSpace(c, folder, folder / pathFromUtf8(Missing));
        } else if (c.act == Act::MoveMissing || c.act == Act::OntoMissing) {
            std::error_code ec;
            if (c.act == Act::MoveMissing) {
                infrastructure::renameEntry(folder / pathFromUtf8(Missing), folder / "moved.mp3", ec);
            } else {
                infrastructure::renameEntry(folder / "plain.mp3", folder / pathFromUtf8(Missing), ec);
            }
            said = ec ? "failed: " + ec.message() : "done";
        } else if (c.act == Act::RemoveMissing) {
            std::string failure;
            said = infrastructure::removeEntry(folder / pathFromUtf8(Missing), failure) ? "done" : "failed: " + failure;
        } else {
            std::string failure;
            said = infrastructure::removeEntry(asked, failure) ? "done" : "failed: " + failure;
        }
        results << c.folder << '\t' << seen << '\t' << said << '\n';
    }
    restoreOverTwins(volume, results);
}

void verify(const fs::path &volume)
{
    std::ifstream results(volume / "results.txt");
    for (const Case &c : Cases) {
        std::string folderName;
        std::string seen;
        std::string said;
        std::getline(results, folderName, '\t');
        std::getline(results, seen, '\t');
        std::getline(results, said);
        if (folderName != c.folder) {
            expect(false, std::string("no result for ") + c.folder);
            return;
        }
        const fs::path folder = volume / c.folder;
        const std::string a = read(fileAt(c, folder, nameOfA(c)));
        const std::string b = read(fileAt(c, folder, PlaceholderB));
        const std::string moved = read(folder / "moved.mp3");
        const std::string what = std::string(c.folder) + " (" + seen + "): said \"" + said + "\"; A " + a + ", B " + b
            + (c.act == Act::Move ? ", moved " + moved : "");
        const bool refused = said.rfind("failed: ", 0) == 0;
        if (c.act >= Act::RemoveMissing) {
            const std::string wanted = c.act == Act::FreeUpSpaceMissing ? "already gone" : "done";
            const bool answered = c.act == Act::MoveMissing
                ? refused && said.find("differ only") == std::string::npos
                : said == wanted;
            const bool placed = c.act != Act::OntoMissing || read(folder / pathFromUtf8(Missing)) == "plain";
            expect(answered && placed && a == "A's bytes" && b == "B's bytes", what);
            continue;
        }
        if (!c.hasB) {
            // One file only, under its other spelling: it is that file.
            expect(said == "done" && a == "gone", what);
            continue;
        }
        const bool kept = b == "B's bytes" && (!c.hasA || a == "A's bytes");
        expect(refused && kept && moved == "gone" && (c.act != Act::Onto || read(folder / "plain.mp3") == "plain"), what);
    }
    std::string name;
    std::string errors;
    std::string removed;
    std::getline(results, name, '\t');
    std::getline(results, errors, '\t');
    std::getline(results, removed);
    const fs::path music = volume / "restore" / "Contents";
    const std::string a = read(music / PlaceholderA);
    const std::string b = read(music / PlaceholderB);
    const std::string added = read(music / pathFromUtf8(Missing));
    expect(added == "new on the stick", "restore beside the two: a new accented file is written: " + added);
    expect(name == "restore" && errors != "0 write errors" && removed == "0" && a == "A's bytes" && b == "B's bytes",
           "restore over the two: " + errors + ", " + removed + " removed; A " + a + ", B " + b);
}

}  // namespace

int main(int argc, char **argv)
{
    testing::freshSeabassHome();
    const std::string mode = argc == 3 ? argv[1] : "";
    const fs::path volume = argv[argc - 1];
    if (mode == "--prepare") {
        prepare(volume);
    } else if (mode == "--verify") {
        verify(volume);
    } else {
        run(volume);
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
