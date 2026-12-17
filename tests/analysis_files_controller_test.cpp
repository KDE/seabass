// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health's check for broken analysis files (#363) on a copy of a
// real export: what it lists, that a stopped one keeps its list, and what a
// library that cannot be read does to it.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QVariantMap>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "application/prefetch_registry.hpp"
#include "gui/analysis_files_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(const QString &got, const QString &wanted, const char *what)
{
    if (got != wanted) {
        std::cerr << "FAILED: " << what << "\n  got:    " << got.toStdString() << "\n  wanted: " << wanted.toStdString()
                  << std::endl;
        ++failures;
    }
}

void waitUntilDone(const AnalysisFilesController &controller, const std::function<void()> &meanwhile = {})
{
    QElapsedTimer timer;
    timer.start();
    while (controller.busy() && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (meanwhile) {
            meanwhile();
        }
    }
}

// Holds a check at the first analysis file it reads, so that what the test
// does meanwhile always comes before the check's end. Set up once: the
// worker of a check that was ended may still be at the hook.
class Hold
{
public:
    Hold()
    {
        infrastructure::readStopsAtForTesting() = [this](const std::string &path) -> std::optional<std::size_t> {
            if (path.find("USBANLZ") != std::string::npos) {
                std::unique_lock<std::mutex> lock(m_mutex);
                // The limit is for a test that fails, not for one that passes.
                m_changed.wait_for(lock, std::chrono::seconds(30), [this] { return !m_held; });
            }
            return std::nullopt;
        };
    }
    void set(bool held)
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_held = held;
        }
        m_changed.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_held = false;
};

// A save of one change that writes nothing.
class Nothing : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("probe:1"); }
    QString description() const override { return QStringLiteral("probe"); }
    QString unit() const override { return QStringLiteral("probes"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }
};

// The states of every file listed, sorted: the fixture's titles are not said.
QString said(const AnalysisFilesController &controller)
{
    QStringList files;
    for (const QVariant &track : controller.broken()) {
        for (const QVariant &file : track.toMap().value("files").toList()) {
            files << file.toMap().value("name").toString() + ' ' + file.toMap().value("state").toString();
        }
    }
    files.sort();
    return files.join(", ") + (controller.stopped() ? "; stopped" : "") + (controller.errorMessage().isEmpty() ? "" : "; error");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    const fs::path stick = testing::scratchRoot() / "analysis_files_controller_test";
    fs::remove_all(stick);
    fs::create_directories(stick);
    testing::sandboxSeabassHome(stick / "home");
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/testshark_t73/stick/PIONEER", stick / "PIONEER",
             fs::copy_options::recursive);
    for (const auto &entry : fs::recursive_directory_iterator(stick)) {
        fs::permissions(entry.path(), fs::perms::owner_write, fs::perm_options::add);
    }
    const QString pioneer = pathToQString(stick / "PIONEER");
    std::vector<fs::path> dats;
    for (const auto &entry : fs::recursive_directory_iterator(stick / "PIONEER" / "USBANLZ")) {
        if (entry.path().extension() == ".DAT") {
            dats.push_back(entry.path());
        }
    }

    static Hold hold;
    AnalysisFilesController controller;
    check(controller.checked() ? "checked" : "", "", "nothing is checked by itself");
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller), "", "a sound stick has none");
    const int tracks = controller.trackCount();
    if (tracks < 3 || controller.checkedCount() != tracks || dats.size() < 3) {
        std::cerr << "FAILED: tracks " << tracks << ", checked " << controller.checkedCount() << ", .DAT " << dats.size()
                  << std::endl;
        return 1;
    }

    std::ofstream(dats[0], std::ios::trunc).close();
    std::ofstream(fs::path(dats[1]).replace_extension("EXT"), std::ios::trunc) << "rubbish";
    fs::remove(dats[2]);
    controller.scan(pioneer);
    waitUntilDone(controller);
    const QString all = "ANLZ0000.DAT damaged, ANLZ0000.DAT missing, ANLZ0000.EXT damaged";
    check(said(controller), all, "each broken file is listed");
    check(QString::number(controller.brokenCount()), "3", "by track");

    // Stopped before it has read the first track's files: a result, of that
    // track at most.
    hold.set(true);
    controller.scan(pioneer);
    controller.stop();
    hold.set(false);
    waitUntilDone(controller);
    check(QString(controller.stopped() ? "stopped" : "") + (controller.checkedCount() <= 1 ? " early" : " late"),
          "stopped early", "a stop ends in a result");
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller), all, "and the next check runs whole again");

    // A save on the stick: what is listed is old then, and a check that runs
    // is stopped and says why.
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    const auto save = [&]() {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        if (!session || !session->stage(std::make_unique<Nothing>())) {
            return false;
        }
        session->setLibraryPaths(pioneer, QString());
        session->save();
        for (int i = 0; finished.isEmpty() && i < 600; ++i) {
            finished.wait(50);
        }
        const QString error = session->lastSummary().value(QStringLiteral("error")).toString();
        if (!error.isEmpty()) {
            std::cerr << "the save: " << error.toStdString() << std::endl;
        }
        return !finished.isEmpty() && error.isEmpty();
    };
    check(controller.outdated() ? "old" : "", "", "not old yet");
    if (!save()) {
        std::cerr << "FAILED: the save did not run" << std::endl;
        return 1;
    }
    check(controller.outdated() ? "old" : "", "old", "old after a save");
    hold.set(true);
    controller.scan(pioneer);
    save();
    hold.set(false);
    check(QString(controller.busy() ? "busy " : "") + (controller.checked() ? "checked " : "")
              + controller.errorMessage().left(24),
          "Seabass started to write", "a check is stopped by a save");
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller) + (controller.outdated() ? " old" : ""), all, "and can be made again after it");

    // A backup restored on the stick writes it without a save, under such a
    // scope of its own: the same then, on another stick nothing.
    {
        auto &writes = application::PrefetchRegistry::instance();
        {
            const auto elsewhere = writes.beginWrite(pathToUtf8(stick) + "2");
        }
        QCoreApplication::processEvents();
        check(controller.outdated() ? "old" : "", "", "a restore on another stick changes nothing");
        {
            const auto restore = writes.beginWrite(pathToUtf8(stick));
            QCoreApplication::processEvents();
            check(controller.outdated() ? "old" : "", "old", "old after a restore");
            controller.scan(pioneer);
            check(controller.busy() ? "busy" : controller.errorMessage().left(18), "Seabass is writing",
                  "no check starts during one");
        }
        hold.set(true);
        controller.scan(pioneer);
        {
            const auto restore = writes.beginWrite(pathToUtf8(stick));
        }
        waitUntilDone(controller);
        hold.set(false);
        check(QString(controller.checked() ? "checked " : "") + controller.errorMessage().left(24),
              "Seabass started to write", "a check is stopped by a restore");
        controller.scan(pioneer);
        waitUntilDone(controller);
        check(said(controller), all, "and can be made again after a restore");
    }

    // What another task came across: listed beside what a check found, once,
    // until a check has read all of them or a task writes the stick.
    {
        const auto met = [&] { return QString::number(controller.met().size()); };
        const QVariantMap listed = controller.broken().first().toMap();
        const QVariantList tracks{QVariantMap{{"filePath", listed.value("filePath")}}, QVariantMap{{"filePath", "/other.mp3"}}};
        controller.noteMet(pioneer, tracks);
        check(met(), "1", "a track the check listed is not said twice");
        // The same file, as another library may write its path.
        const QString otherForm = listed.value("filePath").toString().replace("/", "/./");
        controller.noteMet(pioneer, {QVariantMap{{"filePath", otherForm}}, QVariantMap{{"filePath", "/other.mp3"}}});
        check(met(), "1", "nor when its path is written another way");
        // Stopped within the first track, which may be the listed one.
        hold.set(true);
        controller.scan(pioneer);
        controller.stop();
        hold.set(false);
        waitUntilDone(controller);
        check(controller.met().isEmpty() ? "" : controller.met().last().toMap().value("filePath").toString(), "/other.mp3",
              "a check that was stopped says nothing of them");
        controller.scan(pioneer);
        waitUntilDone(controller);
        check(met(), "0", "one that read them all does");
        AnalysisFilesController fresh;
        fresh.noteMet(pioneer, tracks);
        check(QString::number(fresh.met().size()), "2", "noted before any check");
        {
            const auto write = application::PrefetchRegistry::instance().beginWrite(pathToUtf8(stick));
        }
        QCoreApplication::processEvents();
        check(QString::number(fresh.met().size()), "0", "gone once the stick is written");
    }

    // One library cannot be read: the other's tracks are checked, and said.
    std::ofstream(stick / "PIONEER" / "rekordbox" / "export.pdb", std::ios::trunc) << "not a library";
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick));
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(controller.unreadLibraries().join(','), "DeviceLibrary", "a library that cannot be read is named");
    check(controller.checkedCount() > 0 ? "some" : "none", "some", "and the other one's tracks are checked");

    // None can: an error, and no list that nobody checked.
    std::ofstream(stick / "PIONEER" / "rekordbox" / "exportLibrary.db", std::ios::trunc) << "not a library";
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick));
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller) + (controller.checked() ? " checked" : ""), "; error", "no library at all is an error");

    std::cout << (failures ? "analysis_files_controller_test: FAILED\n" : "analysis_files_controller_test: OK\n");
    return failures ? 1 : 0;
}
