// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Release rig checks FB10 to FB12 (#245): Full Stick Backup and Manage
// Backups when something is in the way, end to end, on virtual sticks
// (rig_virtual_stick.hpp). No stick, no person. A backup counts as good
// when it restores, file for file, the stick it was made of.
//
//   rig_backups <tests/fixtures/testshark_t73> FB10|FB11|FB12
//
// FB10  Two other sticks have backups under this stick's name (#240):
//       "Replace it" deletes the one it names, the other one still
//       restores, and so does this stick's new one. Then the stick's
//       backup write-protected, and as a link (#233): update, compact,
//       delete, vacuum and Replace are all refused, and neither the file
//       nor the link changes. Unprotected again, the update works.
// FB11  The stick pulled in the middle of an update, and exchanged for
//       another one with its name, in the middle of one and before one
//       (#249): the backup stays byte for byte as it was, the next stick
//       gets one of its own, and with the first one back the update works.
// FB12  An update killed in the middle (#255): the page still offers Back
//       Up Now and does not call the backup lost, the backup restores what
//       it held before, and the next run finishes.
//
// A folder has no filesystem UUID: which stick is where is read from a
// file on it, through the controllers' own hooks for tests. A pull is the
// folder renamed away: what is open can still be read, as with a lazy
// unmount, and nothing else can be opened. Windows will not rename a
// folder with files open in it, so FB11 is not run there.

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>

#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/full_backups_controller.hpp"
#include "gui/process_end.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/long_paths.hpp"
#include "nothing_else_running.hpp"
#include "rig_check.hpp"
#include "rig_virtual_stick.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "folder_link.hpp"

using namespace seabass;
using namespace seabass::gui;
using rig::Check;
using rig::need;
using rig::Problems;
using rig::waitUntil;
namespace fs = std::filesystem;

namespace
{

constexpr const char *Label = "MYSTICK";
constexpr const char *IdFile = "rig-stick-id.txt";

// ---- sticks --------------------------------------------------------------------

std::string stickAt(const fs::path &root)
{
    std::error_code ec;
    return fs::exists(root / IdFile, ec) ? rig::readFile(root / IdFile) : std::string(Label) + "-0";
}

void readSticksFromTheirFile()
{
    StickBackupController::setStickReaderForTesting([](const QString &root) {
        infrastructure::system::StickHardwareInfo info;
        info.stickIdentifier = stickAt(pathFromQString(root));
        return info;
    });
    EditSessionRegistry::setStickIdentityProbeForTesting([](const QString &root) {
        const std::string id = stickAt(pathFromQString(root));
        return EditSessionRegistry::ProbedIdentity{QString::fromStdString(id), id.rfind("uuid-", 0) == 0};
    });
}

// A stick's files: the fixture's libraries, and a file that says which
// stick it is.
void makeStick(const fs::path &fixture, const fs::path &root, const std::string &id)
{
    rig::makeVirtualStick(fixture, root);
    rig::writeFile(root / IdFile, id);
    rig::writeFile(root / "Contents" / (id + ".bin"), testing::incompressible(300000, 1 + std::hash<std::string>{}(id)));
}

// Enough that an update can be caught in the middle of reading it.
void addMuchMusic(const fs::path &root)
{
    fs::create_directories(root / "Contents" / "New");
    for (int i = 0; i < 30; ++i) {
        rig::writeFile(root / "Contents" / "New" / (std::to_string(i) + ".bin"), testing::incompressible(2u << 20, 1000 + i));
    }
}

using Tree = std::map<std::string, std::string>;

Tree treeOf(const fs::path &root)
{
    Tree out;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        const std::string path = pathToGenericUtf8(entry.path().lexically_relative(root));
        // Seabass's own folder is made by looking at a stick.
        if (entry.is_regular_file() && path.rfind("Seabass/", 0) != 0) {
            out[path] = rig::readFile(entry.path());
        }
    }
    return out;
}

// What the backup restores to, against the files of the stick it is of.
Problems restores(const fs::path &archive, const Tree &stick)
{
    const fs::path target = testing::scratchRoot() / "restored";
    fs::remove_all(target);
    fs::create_directories(target);
    application::RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = target;
    const auto summary = application::RestoreStickBackup::execute(options);
    Problems out;
    const std::string name = pathToUtf8(archive.filename());
    if (summary.status != application::RestoreSummary::Status::Restored) {
        out.push_back(name + " does not restore: " + summary.message);
    }
    const Tree now = treeOf(target);
    for (const auto &[path, bytes] : stick) {
        const auto it = now.find(path);
        if (it == now.end() || it->second != bytes) {
            out.push_back(name + " restores " + path + (it == now.end() ? " not at all" : " with other content"));
        }
    }
    for (const auto &[path, bytes] : now) {
        if (!stick.count(path)) {
            out.push_back(name + " restores " + path + ", which the stick does not have");
        }
    }
    fs::remove_all(target);
    return out;
}

void backUpAs(const fs::path &stick, const fs::path &archive, const std::string &id, const std::string &label)
{
    fs::create_directories(archive.parent_path());
    application::BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = id;
    options.stickLabel = label;
    options.userName = pathToUtf8(archive.stem());
    need(application::BackupStick::execute(options).status == application::BackupOutcomeStatus::Complete,
         "a backup of " + label + " is made");
}

// An update has begun on the archive and not ended: its journal holds
// something. A finished or rolled back one leaves it empty.
bool updateOpen(const fs::path &archive)
{
    std::error_code ec;
    const auto size = fs::file_size(application::BackupStick::journalPathFor(archive), ec);
    return !ec && size > 0;
}

// ---- the pages -----------------------------------------------------------------

struct Page
{
    Page(const fs::path &mount, const fs::path &backups)
    {
        QObject::connect(&controller, &StickBackupController::previewChanged, [this] { ++previews; });
        // What each run said when it ended, success or not: the page's
        // error is the next preview's by the time it comes to rest.
        QObject::connect(&controller, &StickBackupController::actionFeedback, [this](const QString &message, bool isError) {
            ++outcomes;
            lastOutcome = message.toStdString();
            lastOutcomeFailed = isError;
        });
        controller.configure(QString::fromLatin1(Label), pathToQString(mount / "PIONEER"), pathToQString(mount / "Engine Library"),
                             pathToQString(backups));
        settle(0);
    }
    void settle(int before)
    {
        need(waitUntil([&] { return previews > before && !controller.previewing() && !controller.busy(); }),
             "the backup page comes to rest");
    }
    void rename(const char *name)
    {
        const int before = previews;
        controller.setBackupName(QString::fromLatin1(name));
        settle(before);
    }
    // Back Up Now; what the page said that was an error.
    std::string backUp()
    {
        const int before = previews;
        controller.backUp();
        settle(before);
        return error();
    }
    std::string error() const { return controller.errorMessage().toStdString(); }
    fs::path archive() const { return pathFromQString(controller.archivePath()); }
    // StickBackupPage.qml's canBackUp.
    bool offersBackUp() const
    {
        const QVariantMap last = controller.lastBackup();
        return !controller.busy() && !controller.previewing() && !controller.pendingCancelDecision()
            && controller.blockedBy().isEmpty() && controller.sinceLastBackup().value("enoughFreeSpace", true).toBool()
            && last.value("error").toString().isEmpty() && last.value("updateRefusal").toString().isEmpty();
    }

    StickBackupController controller;
    int previews = 0;
    int outcomes = 0;
    std::string lastOutcome;
    bool lastOutcomeFailed = false;
};

// ---- FB10 ----------------------------------------------------------------------

void protect(const fs::path &file, bool on)
{
    const fs::perms all = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
    fs::permissions(file, on ? all : fs::perms::owner_write, on ? fs::perm_options::remove : fs::perm_options::add);
}

// Everything the pages could do to the backup at `archive`, this stick's
// own, and that must be refused, saying `why`.
Problems refusals(const fs::path &mount, const fs::path &archive, const std::string &why, const std::function<std::string()> &changed)
{
    Problems out;
    const auto after = [&](const std::string &what, const std::string &said) {
        if (said.find(why) == std::string::npos) {
            out.push_back(what + " does not say \"" + why + "\" but \"" + said + "\"");
        }
        if (const std::string how = changed(); !how.empty()) {
            out.push_back(what + ": " + how);
        }
    };
    {
        Page page(mount, archive.parent_path());
        need(page.archive() == archive, "the page is on this stick's backup");
        after("Back Up Now", page.backUp());
        page.controller.compact();
        need(waitUntil([&] { return !page.controller.busy() && !page.controller.previewing(); }), "compact ends");
        after("Compact", page.error());
        page.controller.deleteBackup(pathToQString(archive), StickBackupController::stampOf(pathToQString(archive)));
        need(waitUntil([&] { return !page.controller.busy() && !page.controller.previewing(); }), "delete ends");
        after("Delete on the stick's page", page.error());
    }
    FullBackupsController manage;
    manage.setBackupDirectory(pathToQString(archive.parent_path()));
    manage.refresh();
    const auto idle = [&] { return waitUntil([&] { return !manage.listing() && !manage.deleting() && !manage.vacuuming(); }); };
    need(idle(), "Manage Backups lists");
    manage.vacuumBackup(pathToQString(archive));
    need(idle(), "vacuum ends");
    after("Vacuum", (manage.errorMessage() + manage.statusMessage()).toStdString());
    manage.deleteBackup(pathToQString(archive),
                        QString::fromStdString(application::RestoreStickBackup::fileStamp(archive)));
    need(idle(), "delete ends");
    after("Delete in Manage Backups", manage.errorMessage().toStdString());
    return out;
}

void oneName(Check &check, const fs::path &fixture)
{
    const fs::path root = testing::scratchRoot();
    const fs::path mount = root / Label;
    const fs::path backups = root / "Backups";
    makeStick(fixture, mount, "uuid-A");
    makeStick(fixture, root / "first", "uuid-FIRST");
    makeStick(fixture, root / "second", "uuid-SECOND");
    const Tree ofA = treeOf(mount);
    const Tree ofSecond = treeOf(root / "second");
    const fs::path first = backups / "GIG.zip";
    const fs::path second = backups / "GIG (2).zip";
    backUpAs(root / "first", first, "uuid-FIRST", "FIRST");
    backUpAs(root / "second", second, "uuid-SECOND", "SECOND");
    const std::string firstBytes = rig::readFile(first);
    const std::string secondBytes = rig::readFile(second);

    Page page(mount, backups);
    page.rename("GIG");
    std::cout << "  the dialog names " << page.controller.nameCollidedWith().toStdString() << std::endl;
    check.is("dialog-names-the-first", page.controller.nameCollidedWith() == QLatin1String("FIRST"));

    // Replace, with the backup it names protected.
    protect(first, true);
    page.controller.replaceCollidingBackup();
    check.is("replace-refuses-a-protected-backup",
             !page.error().empty() && fs::exists(first) && rig::readFile(first) == firstBytes && rig::readFile(second) == secondBytes);
    if (fs::exists(first)) {
        protect(first, false);
    } else {
        rig::writeFile(first, firstBytes);
    }
    rig::writeFile(second, secondBytes);

    page.rename(Label);
    page.rename("GIG");
    int before = page.previews;
    page.controller.replaceCollidingBackup();
    page.settle(before);
    check.is("replace-deletes-the-one-it-names", !fs::exists(first) && fs::exists(second) && rig::readFile(second) == secondBytes);
    const std::string said = page.backUp();
    check.is("then-backs-up-under-the-name", said.empty() && page.archive() == first && fs::exists(first));
    check.none("the-new-backup-restores-this-stick", restores(first, ofA));
    check.none("the-other-backup-restores-its-stick", restores(second, ofSecond));

    // This stick's own backup, with something new to update it with.
    const fs::path kept = root / "Protected";
    const fs::path own = kept / (std::string(Label) + ".zip");
    backUpAs(mount, own, "uuid-A", Label);
    const std::string ownBytes = rig::readFile(own);
    rig::writeFile(mount / "Contents" / "later.bin", testing::incompressible(200000, 77));
    const auto changedFile = [&](const fs::path &file) -> std::string {
        std::error_code ec;
        if (!fs::exists(file, ec)) {
            return "the backup is gone";
        }
        if (rig::readFile(file) != ownBytes) {
            return "the backup has changed";
        }
        return {};
    };
    protect(own, true);
    const fs::perms perms = fs::status(own).permissions();
    const Problems onProtected = refusals(mount, own, "is write-protected", [&]() -> std::string {
        const std::string how = changedFile(own);
        return how.empty() && fs::status(own).permissions() != perms ? "its write protection has changed" : how;
    });
    check.none("protected-backup-left-alone", onProtected);

    // As a link to a backup elsewhere.
    const fs::path linked = root / "Linked";
    const fs::path link = linked / own.filename();
    const fs::path real = root / "elsewhere" / own.filename();
    fs::create_directories(linked);
    fs::create_directories(real.parent_path());
    rig::writeFile(real, ownBytes);
    const fs::perms realPerms = fs::status(real).permissions();
    const auto made = testing::linkFileOrFolder(real, real.parent_path(), link);
    need(made.error.empty(), "a link is made: " + made.error);
    const Problems onLink = refusals(mount, link, "is a link", [&]() -> std::string {
        std::error_code ec;
        if (!infrastructure::isSymlinkOrJunction(link, ec)) {
            return "the link is no longer a link";
        }
        const std::string how = changedFile(real);
        return how.empty() && fs::status(real).permissions() != realPerms ? "the permissions of what it leads to have changed" : how;
    });
    check.none("linked-backup-left-alone", onLink);

    // Or everything is refused, whatever it is.
    if (fs::exists(own)) {
        protect(own, false);
    }
    Page again(mount, kept);
    check.is("unprotected-it-is-updated", again.backUp().empty() && again.archive() == own);
    check.none("and-restores-the-stick-as-it-is-now", restores(own, treeOf(mount)));
}

// ---- FB11 ----------------------------------------------------------------------

void pulledOrSwapped(Check &check, const fs::path &fixture)
{
    const fs::path root = testing::scratchRoot();
    const fs::path mount = root / Label;
    const fs::path away = root / "away";
    const fs::path other = root / "other";
    const fs::path backups = root / "Backups";
    const fs::path archive = backups / (std::string(Label) + ".zip");
    makeStick(fixture, mount, "uuid-A");
    makeStick(fixture, other, "uuid-B");
    backUpAs(mount, archive, "uuid-A", Label);
    const std::string before = rig::readFile(archive);
    addMuchMusic(mount);
    const Tree ofA = treeOf(mount);
    const Tree ofB = treeOf(other);

    for (const bool swapped : {false, true}) {
        const std::string name = swapped ? "swapped-mid-update" : "pulled-mid-update";
        bool cut = false;
        std::string said;
        // An update that was over before the pull proves nothing.
        for (int attempt = 1; attempt <= 5 && !cut; ++attempt) {
            rig::writeFile(archive, before);
            Page page(mount, backups);
            need(page.offersBackUp(), "the page offers Back Up Now: " + page.controller.lastBackup().value("error").toString().toStdString());
            const int previews = page.previews;
            const int outcomes = page.outcomes;
            page.controller.backUp();
            const bool writing = waitUntil(
                [&] {
                    std::error_code ec;
                    return !page.controller.busy() || fs::file_size(archive, ec) > before.size() + (4u << 20);
                },
                60);
            const bool pulled = writing && page.controller.busy();
            if (pulled) {
                fs::rename(mount, away);
                if (swapped) {
                    fs::rename(other, mount);
                }
            }
            page.settle(previews);
            // Still busy at the pull is not yet cut: the run's last step
            // commits after every read, and a run that got there finished
            // (its archive rightly changed). Only a run that failed was
            // cut, and what it said is its own outcome, not the preview's
            // after it.
            const bool failed = page.outcomes > outcomes && page.lastOutcomeFailed;
            const bool finished = pulled && !failed;
            cut = pulled && failed;
            said = cut ? page.lastOutcome : std::string();
            std::cout << "  " << name << ", attempt " << attempt << ": "
                      << (cut        ? "in the middle; the backup says: " + said
                          : finished ? "too late, the backup finished before the pull: " + page.lastOutcome
                                     : "too late")
                      << std::endl;
            if (pulled && swapped) {
                fs::rename(mount, other);
            }
            if (pulled) {
                fs::rename(away, mount);
            }
        }
        check.is(name + ":in-the-middle", cut);
        check.is(name + ":said-on-the-page", !said.empty());
        check.is(name + ":backup-byte-for-byte", rig::readFile(archive) == before);
        check.is(name + ":rolled-back", !updateOpen(archive));
    }

    // Exchanged before the press; then B, by its own right.
    rig::writeFile(archive, before);
    {
        Page page(mount, backups);
        fs::rename(mount, away);
        fs::rename(other, mount);
        const std::string said = page.backUp();
        std::cout << "  swapped before the press; the page says: " << said << std::endl;
        check.is("swapped-before:refused", !said.empty() && rig::readFile(archive) == before);
        const std::string then = page.backUp();
        const fs::path second = page.archive();
        check.is("swapped-before:the-other-stick-gets-its-own",
                 then.empty() && second != archive && fs::exists(second) && rig::readFile(archive) == before);
        check.none("swapped-before:which-restores-it", fs::exists(second) ? restores(second, ofB) : Problems{"there is none"});
    }
    fs::rename(mount, other);
    fs::rename(away, mount);
    Page page(mount, backups);
    check.is("back-again:updated", page.offersBackUp() && page.backUp().empty() && page.archive() == archive);
    check.none("back-again:restores-the-stick", restores(archive, ofA));
}

// ---- FB12 ----------------------------------------------------------------------

// The process that is killed.
int backUpToBeKilled(const fs::path &root)
{
    Page page(root / Label, root / "Backups");
    std::cout << "backing up" << std::endl;
    const std::string said = page.backUp();
    std::cout << "the update was over before the kill: " << said << std::endl;
    return 0;
}

void killed(Check &check, const fs::path &fixture)
{
    const fs::path root = testing::scratchRoot() / "killed";
    const fs::path mount = root / Label;
    const fs::path archive = root / "Backups" / (std::string(Label) + ".zip");
    makeStick(fixture, mount, "uuid-A");
    backUpAs(mount, archive, "uuid-A", Label);
    const std::string before = rig::readFile(archive);
    const Tree then = treeOf(mount);
    addMuchMusic(mount);
    const Tree now = treeOf(mount);

    // A killed process leaves its temporary files and its edit lock: both
    // go with this check's scratch folder.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    fs::create_directories(testing::scratchRoot() / "tmp");
    for (const char *variable : {"TMPDIR", "TMP", "TEMP"}) {
        environment.insert(QString::fromLatin1(variable), pathToQString(testing::scratchRoot() / "tmp"));
    }
    bool cut = false;
    for (int attempt = 1; attempt <= 5 && !cut; ++attempt) {
        std::error_code ec;
        fs::remove(application::BackupStick::journalPathFor(archive), ec);
        rig::writeFile(archive, before);
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.setProcessEnvironment(environment);
        process.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--back-up"), pathToQString(root)});
        need(process.waitForStarted(), "the process to kill starts");
        const bool writing = waitUntil(
            [&] { return process.state() == QProcess::NotRunning || fs::file_size(archive, ec) > before.size() + (4u << 20); }, 120);
        const bool running = process.state() == QProcess::Running;
        process.kill();
        process.waitForFinished(30000);
        cut = writing && running && process.exitStatus() == QProcess::CrashExit
            && updateOpen(archive);
        std::cout << "  attempt " << attempt << ": "
                  << (cut ? "killed with " + std::to_string((fs::file_size(archive) - before.size()) >> 20) + " MB added"
                          : "no update cut short: " + process.readAll().trimmed().toStdString())
                  << std::endl;
    }
    if (!check.is("update-cut-short", cut)) {
        return;
    }
    // Restored from a copy: a restore may roll the update back.
    const fs::path copy = testing::scratchRoot() / "copy" / archive.filename();
    fs::create_directories(copy.parent_path());
    fs::copy_file(archive, copy);
    fs::copy_file(application::BackupStick::journalPathFor(archive), application::BackupStick::journalPathFor(copy));
    check.none("restores-what-it-held-before", restores(copy, then));

    Page page(mount, root / "Backups");
    const std::string said = page.controller.lastBackup().value("error").toString().toStdString();
    std::cout << "  the page says: " << (said.empty() ? "nothing against it" : said) << std::endl;
    check.is("not-called-lost", said.find("cannot be recovered") == std::string::npos);
    check.is("page-offers-back-up-now", page.offersBackUp());
    const std::string error = page.backUp();
    std::cout << "  Back Up Now: " << (error.empty() ? "done" : error) << std::endl;
    check.is("next-run-finishes", error.empty() && !updateOpen(archive));
    check.none("and-restores-the-stick-as-it-is-now", restores(archive, now));
}

int run(const std::string &id, const fs::path &fixture)
{
    if (id == "FB10") {
        return rig::runCheck(id,
                             {"dialog-names-the-first", "replace-refuses-a-protected-backup", "replace-deletes-the-one-it-names",
                              "then-backs-up-under-the-name", "the-new-backup-restores-this-stick",
                              "the-other-backup-restores-its-stick", "protected-backup-left-alone", "linked-backup-left-alone",
                              "unprotected-it-is-updated", "and-restores-the-stick-as-it-is-now"},
                             [&](Check &check) { oneName(check, fixture); });
    }
    if (id == "FB11") {
        std::vector<std::string> names;
        for (const char *when : {"pulled-mid-update", "swapped-mid-update"}) {
            for (const char *what : {":in-the-middle", ":said-on-the-page", ":backup-byte-for-byte", ":rolled-back"}) {
                names.push_back(std::string(when) + what);
            }
        }
        names.insert(names.end(), {"swapped-before:refused", "swapped-before:the-other-stick-gets-its-own",
                                   "swapped-before:which-restores-it", "back-again:updated", "back-again:restores-the-stick"});
        return rig::runCheck(id, names, [&](Check &check) { pulledOrSwapped(check, fixture); });
    }
    if (id == "FB12") {
        return rig::runCheck(id,
                             {"update-cut-short", "restores-what-it-held-before", "not-called-lost", "page-offers-back-up-now",
                              "next-run-finishes", "and-restores-the-stick-as-it-is-now"},
                             [&](Check &check) { killed(check, fixture); });
    }
    std::cerr << "no check is called " << id << "\n";
    return 2;
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    if (argc != 3) {
        std::cerr << "usage: rig_backups <tests/fixtures/testshark_t73> FB10|FB11|FB12\n";
        return 2;
    }
    const bool child = std::string(argv[1]) == "--back-up";
    // A home of its own, as in rig_analysis.cpp; the killed process has it too.
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    if (!child) {
        testing::detail::setPathEnv("SEABASS_HOME", testing::scratchRoot() / "home");
        testing::sandboxSettings(testing::scratchRoot() / "config");
    }
    QCoreApplication app(argc, argv);
    readSticksFromTheirFile();
    int result = 1;
    try {
        result = child ? backUpToBeKilled(pathFromUtf8(argv[2])) : run(argv[2], pathFromUtf8(argv[1]));
    } catch (const std::exception &e) {
        std::cout << "  stopped: " << e.what() << std::endl;
    }
    return endProcess(result);
}
