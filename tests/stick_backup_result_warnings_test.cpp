// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The result a Full Stick Backup run leaves behind (#403): a backup that
// finished with warnings says so, how many, and points to Full Stick Backup
// for the details, instead of the plain "done" a clean run gets. A run
// that could not read part of the stick keeps that result's own words, with
// its other warnings not counted on top.

#include <QCoreApplication>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "folder_link.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

// Every case runs, so a failure says which ones.
void expect(bool ok, const std::string &what, const std::string &got = {})
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << (ok || got.empty() ? "" : ", got: " + got) << std::endl;
    failures += ok ? 0 : 1;
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

bool has(const QString &text, const char *part)
{
    return text.contains(QLatin1String(part));
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "stick_backup_result_warnings_test";
    fs::path stick = root / "MYSTICK";
    fs::path backups = root / "Backups";
    std::unique_ptr<StickBackupController> page;
    int previews = 0;
    std::vector<std::pair<QString, bool>> feedback;

    Fixture()
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", std::string(200'000, 'a'));
        StickBackupController::setStickReaderForTesting([](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-A";
            return info;
        });
    }
    ~Fixture()
    {
        walkErrorForTesting = nullptr;
        page.reset();
        StickBackupController::setStickReaderForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void open(const QString &label, const fs::path &rekordboxPath, const fs::path &enginePath)
    {
        page = std::make_unique<StickBackupController>();
        QObject::connect(page.get(), &StickBackupController::previewChanged, [this] { ++previews; });
        QObject::connect(page.get(), &StickBackupController::actionFeedback,
                         [this](const QString &message, bool isError) { feedback.emplace_back(message, isError); });
        page->configure(label, pathToQString(rekordboxPath), pathToQString(enginePath), pathToQString(backups));
        settle();
    }
    void settle()
    {
        const int before = previews;
        assert(seabass::tests::waitUntil([&] { return previews > before && !page->previewing() && !page->busy(); })
               && "the controller settles");
    }
    void backUpAndSettle()
    {
        page->backUp();
        settle();
    }
};

// A backup that finished with warnings: an unreadable catalog (its
// fingerprint could not be taken after the copy) and a file the walk
// skipped. Neither is counted as unread or kept-old, so the run is
// Complete; its result must still say the warnings.
void finishedWithWarningsSaysSo()
{
    Fixture f;
    writeFile(f.stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
    // A file warning, not just a note about the catalog: the walk skips the
    // link and says so. linkFile() makes a real file link on every platform
    // (CreateSymbolicLinkW on Windows, where std::filesystem::create_symlink
    // makes none); a check that cannot make its link has checked nothing.
    // On a disk that holds no links the catalog's warning is the only one.
    const bool noLinks = seabass::testing::diskHoldsNoLinks(f.stick);
    if (noLinks) {
        std::cout << "warnings case: a skipped link as the second warning, and the plural, NOT CHECKED here: "
                     "this disk holds no links\n";
    } else {
        const std::string notLinked =
            seabass::testing::linkFile(f.stick / "Contents" / "a.mp3", f.stick / "Contents" / "link.mp3");
        expect(notLinked.empty(), "warnings case: the link is made on this platform", notLinked);
    }
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    const QString message = f.page->statusMessage();
    expect(f.page->errorMessage().isEmpty(), "warnings case: the run is no error", f.page->errorMessage().toStdString());
    expect(has(message, "warning"), "warnings case: the result says the backup finished with warnings, not just done",
           message.toStdString());
    expect(message.contains(noLinks ? QStringLiteral("finished with 1 warning:") : QStringLiteral("finished with 2 warnings:")),
           "warnings case: the result says how many warnings, as a real plural (\"2 warnings\", not \"2 warning(s)\")",
           message.toStdString());
    expect(!has(message, "warning(s)"), "warnings case: no lazy \"warning(s)\"", message.toStdString());
    expect(has(message, "Some files were skipped or could not be checked"),
           "warnings case: the result says why the warnings are there", message.toStdString());
    expect(has(message, "Full Stick Backup"), "warnings case: the result points to Full Stick Backup for the details",
           message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && f.feedback.back().second,
           "warnings case: the popup is shown the same words, as something to read rather than a done toast");
}

// The other way round: a backup that raised no warning still gets the plain
// done result, without the word "warning" in it.
void cleanRunStillSaysDone()
{
    Fixture f;
    // A real, readable catalog, so the run has nothing to warn about.
    const fs::path catalog = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
                             / "rekordbox" / "rekordbox" / "export.pdb";
    assert(fs::is_regular_file(catalog) && "the anonymized export.pdb fixture is missing");
    fs::create_directories(f.stick / "PIONEER" / "rekordbox");
    fs::copy_file(catalog, f.stick / "PIONEER" / "rekordbox" / "export.pdb");
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    const QString message = f.page->statusMessage();
    expect(f.page->errorMessage().isEmpty(), "clean case: the run is no error", f.page->errorMessage().toStdString());
    expect(message.startsWith(QStringLiteral("Backup complete and verified")),
           "clean case: a backup without warnings still says done", message.toStdString());
    expect(!has(message, "warning"), "clean case: no warning is claimed where there was none", message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && !f.feedback.back().second,
           "clean case: the done toast goes out as before");
}

// A run that had nothing to write but whose walk still skipped the link:
// the result keeps the "nothing changed" and still says the run finished
// with warnings, how many, and where the details are (#403).
void nothingToDoStillSaysWarnings()
{
    Fixture f;
    if (seabass::testing::diskHoldsNoLinks(f.stick)) {
        // The skipped link is the one warning such a run has.
        std::cout << "nothing-to-do case: NOT CHECKED here, this disk holds no links\n";
        return;
    }
    writeFile(f.stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
    const std::string notLinked =
        seabass::testing::linkFile(f.stick / "Contents" / "a.mp3", f.stick / "Contents" / "link.mp3");
    expect(notLinked.empty(), "nothing-to-do case: the link is made on this platform", notLinked);
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    f.backUpAndSettle();
    const QString message = f.page->statusMessage();
    expect(f.page->errorMessage().isEmpty(), "nothing-to-do case: the run is no error", f.page->errorMessage().toStdString());
    expect(message.startsWith(QStringLiteral("Nothing changed since the last backup")),
           "nothing-to-do case: the result still says nothing changed", message.toStdString());
    expect(message.contains(QStringLiteral("finished with 1 warning.")),
           "nothing-to-do case: the result says how many warnings, in the singular (\"1 warning\", not \"1 warning(s)\")",
           message.toStdString());
    expect(!has(message, "warning(s)"), "nothing-to-do case: no lazy \"warning(s)\"", message.toStdString());
    expect(has(message, "Some files were skipped or could not be checked"),
           "nothing-to-do case: the result says why the warnings are there", message.toStdString());
    expect(has(message, "Full Stick Backup"),
           "nothing-to-do case: the result points to Full Stick Backup for the details", message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && f.feedback.back().second,
           "nothing-to-do case: the popup is shown the same words, as something to read rather than a done toast");
}

// A run that could not read part of the stick (a folder the walk could not
// list, so what the backup already has from it is kept) and whose walk
// still raised other warnings (the skipped link): the part-not-read result
// keeps its own words, the warnings are not counted a second time on top.
void partOfStickNotReadPlusWarningsKeepsItsOwnWords()
{
    Fixture f;
    // A real, readable catalog, so the only warning a run can raise here is
    // the skipped link.
    const fs::path catalog = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
                             / "rekordbox" / "rekordbox" / "export.pdb";
    assert(fs::is_regular_file(catalog) && "the anonymized export.pdb fixture is missing");
    fs::create_directories(f.stick / "PIONEER" / "rekordbox");
    fs::copy_file(catalog, f.stick / "PIONEER" / "rekordbox" / "export.pdb");
    writeFile(f.stick / "Contents" / "Album" / "b.mp3", std::string(100'000, 'b'));
    const bool noLinks = seabass::testing::diskHoldsNoLinks(f.stick);
    if (noLinks) {
        std::cout << "part-not-read case: a skipped link as a warning beside it NOT CHECKED here: this disk holds no links\n";
    } else {
        const std::string notLinked =
            seabass::testing::linkFile(f.stick / "Contents" / "a.mp3", f.stick / "Contents" / "link.mp3");
        expect(notLinked.empty(), "part-not-read case: the link is made on this platform", notLinked);
    }
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    if (!noLinks) {
        // The first run completed with the link as its one warning: the count
        // says "1 warning", in the singular.
        expect(f.page->statusMessage().contains(QStringLiteral("finished with 1 warning:")),
               "part-not-read case: the first run says its one warning in the singular (\"1 warning\", not \"1 warning(s)\")",
               f.page->statusMessage().toStdString());
    }

    // The next run cannot list Contents/Album: what the backup already has
    // from there is kept (partOfStickNotRead), and the link is still
    // skipped (a warning).
    walkErrorForTesting = [](WalkStep step, const std::string &path) {
        return step == WalkStep::List && path == "Contents/Album/" ? std::make_error_code(std::errc::io_error)
                                                                   : std::error_code();
    };
    f.backUpAndSettle();
    walkErrorForTesting = nullptr;
    const QString message = f.page->statusMessage();
    expect(f.page->errorMessage().isEmpty(), "part-not-read case: the run is no error",
           f.page->errorMessage().toStdString());
    expect(message.startsWith(QStringLiteral("Part of the stick could not be read")),
           "part-not-read case: the result keeps the part-not-read words", message.toStdString());
    expect(has(message, "Contents/Album"), "part-not-read case: the folder is named", message.toStdString());
    expect(has(message, "back up again"), "part-not-read case: the next step is said", message.toStdString());
    expect(!has(message, "warning"),
           "part-not-read case: the other warnings are not counted a second time on top of it", message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && f.feedback.back().second,
           "part-not-read case: the popup is shown the same words, as something to read rather than a done toast");
}

// A first backup with a file that could not be opened is partial, with
// nothing kept from an earlier one: the job bar does not say "done".
void aPartialFirstBackupIsNotDone()
{
    Fixture f;
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    QString kind;
    QObject::connect(f.page.get(), &StickBackupController::outcome,
                     [&kind](const QString &k, const QString &, int) { kind = k; });
    BackupStickOutcome outcome;
    outcome.status = BackupOutcomeStatus::Complete;
    outcome.filesNotRead = true;
    outcome.notAllRead = true;
    outcome.warnings = {"Contents/a.mp3: could not be read"};
    f.page->finishBackupForTesting(QStringLiteral("backup"), outcome);
    expect(kind == QStringLiteral("filesUnread"), "partial first backup: the job bar says files, not done",
           kind.toStdString());
}

}  // namespace

// A restore of this stick stopped and left exportLibrary.db without its log
// (#481): the result says the way out first, not "Part of the stick could
// not be read" or a count of warnings.
void anUnfinishedRestoreSaysTheWayOutFirst()
{
    Fixture f;
    const fs::path catalog = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
                             / "rekordbox" / "rekordbox" / "export.pdb";
    assert(fs::is_regular_file(catalog) && "the anonymized export.pdb fixture is missing");
    fs::create_directories(f.stick / "PIONEER" / "rekordbox");
    fs::copy_file(catalog, f.stick / "PIONEER" / "rekordbox" / "export.pdb");
    writeFile(f.stick / "PIONEER" / "rekordbox" / "exportLibrary.db", std::string(4096, 'o'));
    writeFile(f.stick / "PIONEER" / "rekordbox" / "exportLibrary.db-wal.seabass-restore-aside", std::string(400, 'l'));
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    const QString message = f.page->statusMessage();
    expect(message.startsWith(QStringLiteral("Restore again, or use Carry On, then back up.")),
           "unfinished-restore case: the result starts with the way out", message.toStdString());
    expect(has(message, "PIONEER/rekordbox/exportLibrary.db") && has(message, "did not finish"),
           "unfinished-restore case: it names the database and why", message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && f.feedback.back().second,
           "unfinished-restore case: the popup is shown the same words, as something to read");
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "stick_backup_result_warnings_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);

    finishedWithWarningsSaysSo();
    cleanRunStillSaysDone();
    nothingToDoStillSaysWarnings();
    partOfStickNotReadPlusWarningsKeepsItsOwnWords();
    aPartialFirstBackupIsNotDone();
    anUnfinishedRestoreSaysTheWayOutFirst();

    fs::remove_all(sandbox, ec);
    if (failures > 0) {
        return 1;
    }
    std::cout << "stick_backup_result_warnings_test: ok\n";
    return 0;
}
