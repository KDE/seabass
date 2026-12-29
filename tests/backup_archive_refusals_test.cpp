// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #233: what Seabass does to a full stick backup's archive that is
// write-protected, or that is a link (archive_refusal.hpp). Every case
// compares the whole scratch folder before and after: each file's bytes,
// permissions and mtime, and what is a link, so an archive, a journal, a
// lock file or a link's target that was touched, made or removed shows.

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "folder_link.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace journal = seabass::infrastructure::stick_backup::journal;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "FAILED: " << what << "\n";
    }
}

// Everything under `folder`, links named and never followed.
void listState(const fs::path &folder, const std::string &prefix, std::map<std::string, std::string> &out)
{
    for (const fs::directory_entry &entry : fs::directory_iterator(folder)) {
        const std::string name = prefix + seabass::pathToUtf8(entry.path().filename());
        std::error_code ec;
        if (seabass::infrastructure::isSymlinkOrJunction(entry.path(), ec)) {
            out[name] = "<link>";
        } else if (fs::is_directory(entry.path())) {
            out[name] = "<dir>";
            listState(entry.path(), name + "/", out);
        } else {
            out[name] = std::to_string(static_cast<unsigned>(fs::status(entry.path()).permissions())) + " "
                + std::to_string(static_cast<long long>(fs::last_write_time(entry.path()).time_since_epoch().count())) + " "
                + readFile(entry.path());
        }
    }
}

std::map<std::string, std::string> stateOf(const fs::path &folder)
{
    std::map<std::string, std::string> state;
    listState(folder, "", state);
    return state;
}

void checkUntouched(const std::map<std::string, std::string> &before, const fs::path &folder, const std::string &what)
{
    const auto after = stateOf(folder);
    for (const auto &[name, content] : before) {
        const auto now = after.find(name);
        check(now != after.end(), what + ": " + name + " is gone");
        check(now == after.end() || now->second == content, what + ": " + name + " changed");
    }
    for (const auto &[name, content] : after) {
        check(before.contains(name), what + ": " + name + " was made");
    }
}

enum class Kind
{
    WriteProtected,
    FileLink,
    FolderLink,  // the junction fallback, forced through the test seam
    DeadLink,
    LinkUnchecked,
    ProtectionUnchecked,
};

const std::vector<Kind> everyKind{Kind::WriteProtected, Kind::FileLink,      Kind::FolderLink,
                                  Kind::DeadLink,       Kind::LinkUnchecked, Kind::ProtectionUnchecked};

bool isLink(Kind kind)
{
    return kind == Kind::FileLink || kind == Kind::FolderLink || kind == Kind::DeadLink;
}

// Set in main(): the scratch folder's disk holds no links (FAT32, exFAT),
// so the kinds that are one are left out. main() says so.
bool noLinks = false;

std::vector<Kind> kindsHere()
{
    std::vector<Kind> kinds;
    for (const Kind kind : everyKind) {
        if (!noLinks || !isLink(kind)) {
            kinds.push_back(kind);
        }
    }
    return kinds;
}

// A stick that changed since its backup, which has dead space (a second
// update), and that backup reached the way `kind` says. A journal and a
// lock file lie beside the archive, so a run that opened or cleared
// either shows; `beside` false leaves them out, so one that made them
// does.
struct Fixture
{
    fs::path root;
    fs::path stick;
    fs::path target;  // a clone's
    fs::path real;    // the archive's own bytes
    fs::path archive; // the path Seabass is given
    std::string label;
    std::string opening;  // how every refusal starts
    BackupStickOptions options;

    Fixture(Kind kind, bool beside)
        : root(seabass::testing::scratchRoot() / seabass::pathFromUtf8("seabass_archive_refusals_Sicherung_\xC3\xBC"))
    {
        reset();
        stick = root / "stick";
        target = root / "target";
        writeFile(target / "keep.txt", "the target's own", 1'700'000'000);
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(30'000, 1), 1'700'000'000);
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 2), 1'700'000'000);
        const fs::path elsewhere = root / "elsewhere";
        const fs::path backups = root / "Backups";
        fs::create_directories(backups);
        real = (isLink(kind) ? elsewhere : backups) / "STICK.zip";
        options.stickRoot = stick;
        options.archivePath = real;
        options.stickIdentifier = "uuid-stick";
        options.stickLabel = "STICK";
        options.freeSpaceMarginBytes = 0;
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(31'000, 3), 1'700'000'100);
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        writeFile(stick / "Contents" / "b.mp3", pseudoRandom(9'000, 4), 1'700'000'200);
        fs::remove(journal::lockPathFor(real));
        fs::remove(journal::journalPathFor(real));
        // Not the 0755 an archive opened for writing is given.
        fs::permissions(real, fs::perms::owner_read | fs::perms::owner_write);

        archive = backups / "STICK.zip";
        options.archivePath = archive;
        switch (kind) {
        case Kind::WriteProtected:
            label = "write-protected";
            opening = "This backup is write-protected, so it is not ";
            fs::permissions(real, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
            break;
        case Kind::FileLink:
        case Kind::FolderLink:
        case Kind::DeadLink: {
            const auto made = seabass::testing::linkFileOrFolder(real, elsewhere, archive, kind == Kind::FolderLink);
            if (!made.error.empty()) {
                std::cerr << made.error << "\n";
            }
            assert(made.error.empty());
            label = made.kind;
            opening = "This backup is a link to another file, so it is not ";
            if (kind == Kind::DeadLink) {
                label = "dead " + label;
                fs::rename(elsewhere, root / "moved away");
            }
            break;
        }
        case Kind::LinkUnchecked:
        case Kind::ProtectionUnchecked: {
            const ArchiveCheck fails = kind == Kind::LinkUnchecked ? ArchiveCheck::Link : ArchiveCheck::WriteProtection;
            label = fails == ArchiveCheck::Link ? "link check failed" : "write-protection check failed";
            opening = std::string("Seabass could not check whether this backup is ")
                + (fails == ArchiveCheck::Link ? "a link (" : "write-protected (");
            archiveCheckErrorForTesting = [fails](const fs::path &, ArchiveCheck asked) {
                return asked == fails ? std::make_error_code(std::errc::io_error) : std::error_code();
            };
            break;
        }
        }
        if (beside) {
            label += ", journal and lock file beside it";
            writeFile(journal::journalPathFor(archive), "a journal nobody may clear", 1'700'000'300);
            writeFile(journal::lockPathFor(archive), "a lock file", 1'700'000'300);
        }
    }
    ~Fixture()
    {
        archiveCheckErrorForTesting = nullptr;
        reset();
    }

    // Links go as links, and a write-protected file is made writable
    // first: Windows removes none.
    void reset() const
    {
        std::error_code ec;
        const fs::path left = root / "Backups" / "STICK.zip";
        if (seabass::infrastructure::isSymlinkOrJunction(left, ec)) {
            if (!seabass::testing::unlinkFolder(left).empty()) {
                fs::remove(left, ec);
            }
        } else if (fs::exists(left, ec)) {
            fs::permissions(left, fs::perms::owner_write, fs::perm_options::add, ec);
        }
        fs::remove_all(root, ec);
        assert(!fs::exists(root));
    }
};

void forEveryKind(const std::function<void(Fixture &)> &run)
{
    for (const Kind kind : kindsHere()) {
        for (const bool beside : {false, true}) {
            Fixture f(kind, beside);
            run(f);
        }
    }
}

void checkRefusal(const std::string &message, const Fixture &f, const std::string &notDone, const std::string &what)
{
    check(message.starts_with(f.opening) && message.find("so it is not " + notDone + ".") != std::string::npos,
          what + ": the message is \"" + message + "\"");
}

void compaction()
{
    forEveryKind([](Fixture &f) {
        const std::string what = "compact, " + f.label;
        const auto before = stateOf(f.root);
        const CompactionPreflight preflight = CompactStickBackup::preflight(f.archive, 0);
        checkRefusal(preflight.refused, f, "compacted", what + ", preflight");
        check(preflight.reclaimableBytes == 0 && !preflight.suggested, what + ": nothing is offered");
        CompactStickBackupOptions options;
        options.archivePath = f.archive;
        options.freeSpaceMarginBytes = 0;
        const CompactionOutcome outcome = CompactStickBackup::execute(options);
        check(outcome.status == CompactionOutcome::Status::Refused, what + ": the status is Refused");
        checkRefusal(outcome.message, f, "compacted", what);
        checkUntouched(before, f.root, what);
    });
    std::cout << "compaction checked\n";
}

void update()
{
    for (const Kind kind : kindsHere()) {
        for (const bool beside : {false, true}) {
            Fixture f(kind, beside);
            const std::string what = "update, " + f.label;
            const auto before = stateOf(f.root);
            const BackupPreview preview = BackupStick::preview(f.options);
            checkRefusal(preview.updateRefused, f, "updated", what + ", preview");
            if (kind == Kind::FolderLink || kind == Kind::DeadLink) {
                check(preview.error == preview.updateRefused, what + ": the preview says why, not \"first backup\"");
            } else {
                check(preview.error.empty() && preview.archiveExists && preview.added == 1,
                      what + ": the preview still says what changed");
            }
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            check(outcome.status == BackupOutcomeStatus::Failed && !outcome.pending, what + ": the run fails");
            checkRefusal(outcome.message, f, "updated", what);
            checkUntouched(before, f.root, what);
        }
    }
    std::cout << "update checked\n";
}

// A clone updates the backup first: refused there, the target stick must
// not have been written, and the message says why.
void clone()
{
    forEveryKind([](Fixture &f) {
        const std::string what = "clone, " + f.label;
        CloneStickOptions options;
        options.backup = f.options;
        options.targetRoot = f.target;
        options.targetLabel = "STICK";
        options.exact = true;  // would remove keep.txt
        const auto before = stateOf(f.root);
        const CloneStickPreview preview = CloneStick::preview(options);
        checkRefusal(preview.error, f, "updated", what + ", preview");
        const CloneStickOutcome outcome = CloneStick::execute(options);
        check(outcome.status == CloneStickOutcome::Status::Refused, what + ": the status is Refused");
        check(!outcome.restoreStarted, what + ": the restore never started");
        checkRefusal(outcome.message, f, "updated", what);
        check(outcome.message.ends_with("The target was not touched.")
                  && outcome.message.find("another name") == std::string::npos,
              what + ": the message is \"" + outcome.message + "\"");
        checkUntouched(before, f.root, what);
    });
    std::cout << "clone checked\n";
}

void deletion()
{
    for (const Kind kind : kindsHere()) {
        for (const bool beside : {false, true}) {
            Fixture f(kind, beside);
            const std::string what = "delete, " + f.label;
            // A stopped vacuum's leftovers go with a deleted backup, and
            // stay with one that is not.
            fs::path leftover = f.archive;
            leftover += ".vacuuming";
            writeFile(leftover, "half a copy", 1'700'000'400);
            const auto before = stateOf(f.root);
            for (const ManagedStickBackup &row : ManageStickBackups::list(f.archive.parent_path(), {})) {
                // One sentence for both where vacuum is refused too.
                checkRefusal(row.deleteRefusal, f, row.description.vacuumRefusal.empty() ? "deleted" : "vacuumed or deleted",
                             what + ", listed");
            }
            const DeleteStickBackupResult result = ManageStickBackups::remove(f.archive);
            check(result.status == DeleteStickBackupResult::Status::Refused, what + ": the status is Refused");
            checkRefusal(result.message, f, "deleted", what);
            checkUntouched(before, f.root, what);
        }
    }
    // A damaged backup is named as one to delete; when Manage Backups will
    // not, that and what helps instead.
    Fixture f(Kind::WriteProtected, false);
    fs::permissions(f.real, fs::perms::owner_write, fs::perm_options::add);
    check(ManageStickBackups::list(f.archive.parent_path(), {}).at(0).deleteRefusal.empty(), "a writable one is deletable");
    writeFile(f.real, "not a zip", 1'700'000'500);
    const std::string plain = BackupStick::preview(f.options).error;
    check(plain.ends_with("cannot be recovered."), "damaged and writable: \"" + plain + "\"");
    fs::permissions(f.real, fs::perms::owner_read);
    const std::string refused = BackupStick::preview(f.options).error;
    check(refused.ends_with("cannot be recovered. This backup is write-protected, so it is not deleted. "
                            "Remove the write protection, delete it from Manage Backups, then back up again."),
          "damaged and write-protected: \"" + refused + "\"");

    // The archive already gone, its journal not: the journal goes, under
    // the lock, so a backup under the name can be made again.
    fs::permissions(f.real, fs::perms::owner_write, fs::perm_options::add);
    fs::remove(f.real);
    {
        using namespace seabass::infrastructure::stick_backup;
        PosixArchiveFile journalFile(journal::journalPathFor(f.archive), PosixArchiveFile::OpenMode::ReadWrite);
        journal::write(journalFile, JournalRecord{1'000'000, 900'000});
    }
    {
        seabass::infrastructure::backup::StickWriteLock writer(journal::lockPathFor(f.archive));
        check(ManageStickBackups::remove(f.archive).status == DeleteStickBackupResult::Status::Busy
                  && fs::exists(journal::journalPathFor(f.archive)),
              "an orphan journal somebody may be writing stays");
    }
    check(ManageStickBackups::remove(f.archive).status == DeleteStickBackupResult::Status::Gone, "gone is said as gone");
    check(!fs::exists(journal::journalPathFor(f.archive)), "the orphan journal is removed");
    const BackupStickOutcome again = BackupStick::execute(f.options);
    check(again.status == BackupOutcomeStatus::Complete, "a new backup under the name: \"" + again.message + "\"");
    // Last: every fixture uses the one folder.
    if (!noLinks) {
        Fixture linked(Kind::FileLink, false);
        if (fs::is_regular_file(linked.archive)) {  // not the Windows fallback junction
            writeFile(linked.real, "not a zip", 1'700'000'500);
            const std::string said = BackupStick::preview(linked.options).error;
            check(said.ends_with("so it is not deleted. Remove the link yourself in the backup folder, then back up again.")
                      && said.find("Delete it from Manage Backups") == std::string::npos,
                  "damaged and a link: \"" + said + "\"");
        }
    }
    std::cout << "deletion checked\n";
}

// A restore of a backup whose last update did not finish: it restores the
// last finished state, and leaves the archive and the journal as they are
// where it rolled the update back in an ordinary one.
void restoreAfterAnUnfinishedUpdate()
{
    using namespace seabass::infrastructure::stick_backup;
    struct Case
    {
        Kind kind;
        bool besideTheRealFile = false;
    };
    for (const Case &c : {Case{Kind::WriteProtected}, Case{Kind::FileLink}, Case{Kind::FileLink, true},
                          Case{Kind::LinkUnchecked}, Case{Kind::ProtectionUnchecked}}) {
        const Kind kind = c.kind;
        if (noLinks && isLink(kind)) {
            continue;
        }
        Fixture f(kind, false);
        if (!fs::is_regular_file(f.archive)) {
            // Windows without the file-link right: the fallback junction
            // is a folder, and no restore takes one.
            assert(f.label == "junction");
            std::cout << "restore through a link: no file link here (a junction), so nothing to restore from\n";
            continue;
        }
        const std::string what = "restore, " + f.label + (c.besideTheRealFile ? ", journal beside the real file" : "");
        const bool isProtected = kind == Kind::WriteProtected;
        fs::permissions(f.real, fs::perms::owner_write, fs::perm_options::add);
        std::uint64_t eocd = 0;
        {
            PosixArchiveFile archive(f.real, PosixArchiveFile::OpenMode::ReadOnly);
            eocd = Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset;
        }
        {
            PosixArchiveFile journalFile(journal::journalPathFor(c.besideTheRealFile ? f.real : f.archive),
                                         PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{fs::file_size(f.real), eocd});
        }
        std::ofstream(f.real, std::ios::binary | std::ios::app) << std::string(4096, 'x');
        if (isProtected) {
            // All three in one call, or MSVC leaves the file writable.
            fs::permissions(f.real, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                            fs::perm_options::remove);
        }
        RestoreOptions options;
        options.archivePath = f.archive;
        options.targetRoot = f.root / "restored";
        options.freeSpaceMarginBytes = 0;
        fs::create_directories(options.targetRoot);
        auto before = stateOf(f.root);
        const std::string listed = RestoreStickBackup::describe(f.archive).error;
        check(listed.empty(), what + ": listed as readable (" + listed + ")");
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        check(summary.status == RestoreSummary::Status::Restored, what + ": restored (" + summary.message + ")");
        check(readFile(options.targetRoot / "Contents" / "a.mp3") == pseudoRandom(31'000, 3),
              what + ": the last finished state");
        // A restore makes the lock file, and the stick's files.
        fs::remove_all(options.targetRoot);
        fs::create_directories(options.targetRoot);
        fs::remove(journal::lockPathFor(f.archive));
        checkUntouched(before, f.root, what);
    }
    std::cout << "restore after an unfinished update checked\n";
}

// Protected (or no longer checkable) while the new copy was written: the
// archive is not replaced, and the copy goes.
void refusedJustBeforeTheReplace()
{
    for (const bool vacuum : {false, true}) {
        const std::string what = vacuum ? "vacuum, late" : "compact, late";
        Fixture f(Kind::ProtectionUnchecked, false);
        const fs::path temp = vacuum ? VacuumStickBackup::temporaryPathFor(f.archive) : CompactStickBackup::temporaryPathFor(f.archive);
        archiveCheckErrorForTesting = [temp](const fs::path &, ArchiveCheck) {
            return fs::exists(temp) ? std::make_error_code(std::errc::io_error) : std::error_code();
        };
        const std::string before = readFile(f.real);
        bool refused = false;
        if (vacuum) {
            VacuumStickBackupOptions options;
            options.archivePath = f.archive;
            options.freeSpaceMarginBytes = 0;
            refused = VacuumStickBackup::execute(options).status == VacuumOutcome::Status::Refused;
        } else {
            CompactStickBackupOptions options;
            options.archivePath = f.archive;
            options.freeSpaceMarginBytes = 0;
            refused = CompactStickBackup::execute(options).status == CompactionOutcome::Status::Refused;
        }
        check(refused, what + ": the status is Refused");
        check(readFile(f.real) == before, what + ": the archive is as it was");
        check(!fs::exists(temp), what + ": the copy is removed");
    }
    std::cout << "refusal just before the replace checked\n";
}

#if !defined(_WIN32)
// A file of root's: only looked at, by the rule alone.
void anotherUsersFile()
{
    const std::string said = refusalFor("/etc/passwd", ArchiveAction::Update);
    check(said == "This backup belongs to another user, so it is not updated. Give this backup another name to start a new one.",
          "another user's file: \"" + said + "\"");
}
#endif

// What must go on working: a first backup, an update of an ordinary
// archive, and both, with compaction, inside a linked backup folder. Where
// the disk holds no links, in the ordinary one.
void stillDone()
{
    Fixture f(noLinks ? Kind::WriteProtected : Kind::FolderLink, false);
    if (noLinks) {
        fs::permissions(f.real, fs::perms::owner_write, fs::perm_options::add);
    }
    // The link is to the folder "elsewhere"; its STICK.zip is a file.
    const fs::path folder = noLinks ? f.archive.parent_path() : f.archive;
    const std::string where = noLinks ? "in an ordinary folder" : "in a linked folder";
    f.options.archivePath = folder / "STICK.zip";
    check(BackupStick::preview(f.options).updateRefused.empty(), where + ": no refusal");
    check(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete, where + ": updated");
    CompactStickBackupOptions compact;
    compact.archivePath = f.options.archivePath;
    compact.freeSpaceMarginBytes = 0;
    check(CompactStickBackup::execute(compact).status == CompactionOutcome::Status::Compacted,
          where + ": compacted");
    f.options.archivePath = folder / "new folder" / "NEW.zip";
    check(BackupStick::preview(f.options).updateRefused.empty(), "nothing there yet: no refusal");
    check(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete, "a first backup is made");
    std::cout << where << ", and a first backup, checked\n";
}

}  // namespace

int main()
{
    noLinks = seabass::testing::diskHoldsNoLinks(seabass::testing::scratchRoot());
    if (noLinks) {
        std::cout << "a backup that is a link, a dead link or in a linked folder: NOT CHECKED here, this disk holds no links\n";
    }
    compaction();
    update();
    clone();
    deletion();
    restoreAfterAnUnfinishedUpdate();
    refusedJustBeforeTheReplace();
#if !defined(_WIN32)
    anotherUsersFile();
#endif
    stillDone();
    if (failures > 0) {
        std::cout << failures << " checks failed\n";
        return 1;
    }
    std::cout << "backup_archive_refusals_test passed\n";
    return 0;
}
