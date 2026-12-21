// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The result a Full Stick Backup run leaves behind (#403): a backup that
// finished with warnings says so, how many, and points to Full Stick Backup
// for the details, instead of the plain "done" a clean run gets.

#include <QCoreApplication>
#include <QThread>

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
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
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
        for (int i = 0; i < 6000; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            QThread::msleep(10);
            if (previews > before && !page->previewing() && !page->busy()) {
                return;
            }
        }
        assert(false && "the controller never settled");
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
    const std::string notLinked =
        seabass::testing::linkFile(f.stick / "Contents" / "a.mp3", f.stick / "Contents" / "link.mp3");
    expect(notLinked.empty(), "warnings case: the link is made on this platform", notLinked);
    const int expectedWarnings = 2;
    f.open(QStringLiteral("MYSTICK"), f.stick / "PIONEER", {});
    f.backUpAndSettle();
    const QString message = f.page->statusMessage();
    expect(f.page->errorMessage().isEmpty(), "warnings case: the run is no error", f.page->errorMessage().toStdString());
    expect(has(message, "warning"), "warnings case: the result says the backup finished with warnings, not just done",
           message.toStdString());
    expect(has(message, "Full Stick Backup"), "warnings case: the result points to Full Stick Backup for the details",
           message.toStdString());
    expect(message.contains(QString::number(expectedWarnings) + QStringLiteral(" warning")),
           "warnings case: the result says how many warnings", message.toStdString());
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
    expect(message.contains(QStringLiteral("1 warning")),
           "nothing-to-do case: the result says how many warnings", message.toStdString());
    expect(has(message, "Full Stick Backup"),
           "nothing-to-do case: the result points to Full Stick Backup for the details", message.toStdString());
    expect(!f.feedback.empty() && f.feedback.back().first == message && f.feedback.back().second,
           "nothing-to-do case: the popup is shown the same words, as something to read rather than a done toast");
}

}  // namespace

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

    fs::remove_all(sandbox, ec);
    if (failures > 0) {
        return 1;
    }
    std::cout << "stick_backup_result_warnings_test: ok\n";
    return 0;
}
