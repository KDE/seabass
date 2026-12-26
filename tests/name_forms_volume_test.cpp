// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Files with accented names on a FAT32 or exFAT volume on a Mac (#478), run by
// tests/macos_on_volume.sh on an image of its own.
//
// A name can be stored composed (one code point for the accented letter) or
// decomposed (the letter and a combining mark), and a listing always answers
// decomposed. What the other spelling can do depends on the filesystem and the
// macOS version. Measured on macOS 26.6: exFAT removes a file or folder only
// by the stored spelling, FAT32 renames only by the stored spelling. The
// checks here ask for the result only, so they hold on a version that takes
// either spelling too; each run prints which behaviour it met.

#include <QString>
#include <QStringList>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/moved_files.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"

#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using namespace seabass::application;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

enum class Form { Composed, Decomposed };

std::string e(Form form)
{
    return form == Form::Composed ? "\xc3\xa9" : "e\xcc\x81";
}

std::string word(Form form)
{
    return form == Form::Composed ? "composed" : "decomposed";
}

const Form Forms[] = {Form::Composed, Form::Decomposed};

fs::path at(const fs::path &folder, const std::string &utf8)
{
    return folder / pathFromUtf8(utf8);
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// The names a listing gives, but for the AppleDouble files macOS makes.
std::vector<std::string> names(const fs::path &folder)
{
    std::vector<std::string> found;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(folder, ec)) {
        const std::string name = pathToUtf8(entry.path().filename());
        if (name.rfind("._", 0) != 0) {
            found.push_back(name);
        }
    }
    return found;
}

std::size_t count(const fs::path &folder)
{
    return names(folder).size();
}

fs::path fresh(const fs::path &volume, const std::string &name)
{
    const fs::path folder = volume / name;
    fs::create_directories(folder);
    return folder;
}

void printBehaviour(const fs::path &volume)
{
    const fs::path folder = fresh(volume, "behaviour");
    write(at(folder, "a" + e(Form::Composed)), "x");
    std::error_code ec;
    const bool removed = fs::remove(at(folder, "a" + e(Form::Decomposed)), ec);
    write(at(folder, "b" + e(Form::Composed)), "x");
    std::error_code renameEc;
    fs::rename(at(folder, "b" + e(Form::Decomposed)), folder / "b2", renameEc);
    std::cout << "this volume, composed file asked for decomposed: remove " << (removed ? "works" : "removes nothing")
              << ", rename " << (renameEc ? "fails: " + renameEc.message() : std::string("works")) << std::endl;
}

// removeEntry(), which most removals go through.
void removeEntryCases(const fs::path &volume)
{
    for (const Form stored : Forms) {
        for (const Form asked : Forms) {
            const std::string label = "removeEntry, stored " + word(stored) + ", asked " + word(asked);
            const fs::path folder = fresh(volume, "entry-" + word(stored) + "-" + word(asked));
            write(at(folder, "f" + e(stored) + ".mp3"), "x");
            fs::create_directory(at(folder, "d" + e(stored)));
            std::string failure;
            const bool file = infrastructure::removeEntry(at(folder, "f" + e(asked) + ".mp3"), failure);
            expect(file, label + ": the file (" + failure + ")");
            failure.clear();
            const bool directory = infrastructure::removeEntry(at(folder, "d" + e(asked)), failure);
            expect(directory, label + ": the empty folder (" + failure + ")");
            expect(count(folder) == 0, label + ": nothing left, " + std::to_string(count(folder)) + " there");
        }
    }
}

// Free Up Space, and deleting a playlist with its tracks.
void pendingDeletionCases(const fs::path &volume)
{
    for (const Form stored : Forms) {
        for (const Form asked : Forms) {
            const std::string label = "Free Up Space, stored " + word(stored) + ", asked " + word(asked);
            const fs::path stick = fresh(volume, "free-" + word(stored) + "-" + word(asked));
            const fs::path music = fresh(stick, "Contents");
            write(at(music, "Caf" + e(stored) + ".mp3"), "audio");
            infrastructure::cleanup::PendingDeletion entry;
            entry.format = "rekordbox";
            entry.filePath = pathToUtf8(at(music, "Caf" + e(asked) + ".mp3"));
            infrastructure::cleanup::PendingDeletionManifest manifest(
                pathToUtf8(testing::scratchRoot() / ("manifest-" + word(stored) + word(asked))));
            manifest.append(entry);
            const auto outcomes = infrastructure::cleanup::applyPendingDeletions({entry}, pathToUtf8(stick), manifest);
            const bool saysDeleted = outcomes.size() == 1
                && outcomes[0].status == infrastructure::cleanup::PendingDeletionOutcome::Status::Deleted;
            expect(saysDeleted, label + ": deleted" + (outcomes.empty() ? "" : " (" + outcomes[0].failureReason + ")"));
            expect(count(music) == 0, label + ": the file is gone");
            expect(!saysDeleted || count(music) == 0, label + ": not said to be deleted while it is there");
        }
    }
}

// The sweep of what an import that was stopped left behind.
void importLeftoverCases(const fs::path &volume)
{
    for (const Form stored : Forms) {
        const std::string label = "leftover of an import, stored " + word(stored);
        const fs::path stick = fresh(volume, "sweep-" + word(stored));
        const fs::path album = fresh(stick, "Contents");
        write(at(album, "S" + e(stored) + ".mp3" + infrastructure::track_import::ImportTempSuffix), "half");
        const auto removed = infrastructure::track_import::sweepImportLeftovers(stick, album);
        expect(count(album) == 0, label + ": gone, " + std::to_string(count(album)) + " there");
        expect(removed.size() == 1 || count(album) != 0, label + ": counted when gone");
    }
}

// Moving a moved file back to where the libraries expect it, and Undo.
void movedFileCases(const fs::path &volume)
{
    for (const Form stored : Forms) {
        const std::string label = "moved file, stored " + word(stored);
        const fs::path stick = fresh(volume, "moved-" + word(stored));
        const fs::path pioneer = stick / "PIONEER";
        write(pioneer / "rekordbox" / "export.pdb", "pdb-original");
        const fs::path from = fresh(stick / "Contents", "New");
        const fs::path to = fresh(stick / "Contents", "Old");
        write(at(from, "M" + e(stored) + ".mp3"), "audio bytes");

        // The file as a scan lists it, the expected place as a database
        // stores it.
        const std::string listed = pathToUtf8(at(from, names(from).at(0)));
        const std::string expected = pathToUtf8(at(to, "M" + e(Form::Composed) + ".mp3"));
        domain::Track file;
        file.format = "disk";
        file.isUnreferenced = true;
        file.sourceId = listed;
        file.filePath = listed;
        file.filename = pathToUtf8(pathFromUtf8(listed).filename());
        file.fileSizeBytes = 11;
        domain::Track row;
        row.format = "rekordbox";
        row.sourceId = "7";
        row.filePath = expected;
        row.title = "M";
        domain::MovedFileFinding finding;
        finding.expectedPath = expected;
        finding.rows = {row};
        finding.candidates.push_back({file, domain::MovedFileCandidate::Confidence::High, "the same"});
        auto change = std::make_shared<RelocateMovedFileChange>(finding, file, pathToQString(pioneer));

        const auto run = [&](const std::shared_ptr<PendingChange> &one) {
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(pioneer), {});
            return runSaveLoop({one}, ctx);
        };
        const auto result = run(change);
        const bool done = result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty();
        expect(done, label + ": repaired (" + result.error.toStdString() + ")");
        expect(count(to) == 1 && count(from) == 0, label + ": the file is where it is expected");
        expect(!done || (count(to) == 1 && count(from) == 0), label + ": not said to be repaired while it is not");
        if (!done || result.backups.empty()) {
            continue;
        }
        const auto undone = run(std::make_shared<RestoreBackupsChange>(result.backups));
        expect(undone.error.isEmpty(), label + ": Undo (" + undone.error.toStdString() + ")");
        expect(count(from) == 1 && count(to) == 0, label + ": Undo moved it back");
    }
}

// A database or analysis file replaced whole, under its other spelling.
void durableWriteCases(const fs::path &volume)
{
    for (const Form stored : Forms) {
        const Form asked = stored == Form::Composed ? Form::Decomposed : Form::Composed;
        const std::string label = "durable write, stored " + word(stored) + ", asked " + word(asked);
        const fs::path folder = fresh(volume, "durable-" + word(stored));
        write(at(folder, "w" + e(stored)), "old");
        const bool written = infrastructure::writeFileDurablyAtomic(pathToUtf8(at(folder, "w" + e(asked))),
                                                                    std::string("new"));
        expect(written && count(folder) == 1 && read(at(folder, "w" + e(stored))) == "new",
               label + ": one file with the new content, " + std::to_string(count(folder)) + " there");
    }
}

// Restoring a stick backup exactly: what the backup lacks goes, and what it
// holds stays one file, whichever spelling either side has.
void exactRestoreCases(const fs::path &volume)
{
    const fs::path source = testing::scratchRoot() / "restore-source";
    const fs::path archive = testing::scratchRoot() / "Seabass Backups" / "STICK.zip";
    const fs::path target = fresh(volume, "restore-target");
    const char *const mark = ".test-this-is-the-stick";
    infrastructure::paths::setStickRootRuleForTesting(
        [mark](const fs::path &folder) { return fs::exists(folder / mark); });

    write(source / "PIONEER" / "rekordbox" / "export.pdb", "pdb");
    write(at(source / "Contents", "One" + e(Form::Composed) + ".mp3"), "one from the backup");
    write(at(source / "Contents", "Two" + e(Form::Decomposed) + ".mp3"), "two from the backup");
    BackupStickOptions backup;
    backup.stickRoot = source;
    backup.archivePath = archive;
    backup.stickIdentifier = "uuid";
    backup.stickLabel = "STICK";
    expect(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete, "exact restore: the backup is made");

    write(target / mark, "x");
    const fs::path music = fresh(target, "Contents");
    // The backup's two files, each under the other spelling.
    write(at(music, "One" + e(Form::Decomposed) + ".mp3"), "older");
    write(at(music, "Two" + e(Form::Composed) + ".mp3"), "older");
    // And what the backup does not have.
    write(at(music, "Extra" + e(Form::Composed) + ".mp3"), "extra");
    write(at(music, "Spare" + e(Form::Decomposed) + ".mp3"), "extra");
    write(at(at(music, "Dossi" + e(Form::Composed)), "in.mp3"), "extra");

    RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = target;
    options.targetIsStick = true;
    options.exact = true;
    const RestoreSummary summary = RestoreStickBackup::execute(options);
    std::cout << "exact restore says: " << summary.extrasRemoved << " removed; " << summary.message << std::endl;
    for (const std::string &warning : summary.warnings) {
        std::cout << "  warning: " << warning << std::endl;
    }
    for (const std::string &name : names(music)) {
        std::cout << "  there: " << name << " (" << name.size() << " bytes of name)" << std::endl;
    }
    expect(count(music) == 2, "exact restore: the two files of the backup and nothing else, "
                                  + std::to_string(count(music)) + " there");
    expect(read(at(music, "One" + e(Form::Composed) + ".mp3")) == "one from the backup",
           "exact restore: the first file has the backup's content");
    expect(read(at(music, "Two" + e(Form::Composed) + ".mp3")) == "two from the backup",
           "exact restore: the second file has the backup's content");
    infrastructure::paths::setStickRootRuleForTesting(nullptr);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2 || !fs::is_directory(argv[1])) {
        std::cerr << "usage: name_forms_volume_test <mount point of a volume for this test alone>\n";
        return 1;
    }
    testing::freshSeabassHome();
    const fs::path volume = pathFromUtf8(argv[1]);
    printBehaviour(volume);
    removeEntryCases(volume);
    pendingDeletionCases(volume);
    importLeftoverCases(volume);
    movedFileCases(volume);
    durableWriteCases(volume);
    exactRestoreCases(volume);
    std::cout << (failures ? "FAILED checks: " + std::to_string(failures) : std::string("all cases passed")) << std::endl;
    return failures ? 1 : 0;
}
