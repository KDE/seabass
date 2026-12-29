// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A warm of the kept counts stuck in a read of the stick does not hold up
// the controller's end, and so the app's quit (#198). The read that does
// not return is the listing's read of a kept record, held by the test's
// hook (setKeptRecordReadHookForTesting()) until released, as a read of a
// stick that stopped answering is held by the system.
//
// 1. A listing told to stop asks between the records and reads none
//    more: with the token already cancelled the hook is never called.
// 2. The controller goes while its warm is held in the read: its
//    destructor comes back within its moment (1 s), not when the read
//    does.
// 2b. With a count held in its read as well as a warm, the two share the
//    one moment: the close takes one, not one each.
// 2c. The stick goes while its warm reads the libraries, after the names
//     were listed: the warm does not list them again.
// 2d. The same for a count.
// 3. Once the app is shutting down the controller does not wait at all.
//
// A watchdog releases the read after WatchdogSeconds, so that a destructor
// that waits for it (the fault) ends the test as a failure with the time
// it took, and never hangs it.

#include <QCoreApplication>
#include <QString>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "application/ports/cancellation_token.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/original_analysis_controller.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using Clock = std::chrono::steady_clock;

namespace
{

constexpr int WatchdogSeconds = 8;

// At once, without exit handlers: a warm may still be held on the pool.
void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        std::fflush(nullptr);
        std::_Exit(1);
    }
}

void touch(const fs::path &file)
{
    std::ofstream(file) << "x";
}

// The read that does not return until released.
struct HeldRead
{
    std::mutex mutex;
    std::condition_variable changed;
    int entered = 0;
    bool released = false;

    void enter()
    {
        std::unique_lock lock(mutex);
        ++entered;
        changed.notify_all();
        changed.wait(lock, [&] { return released; });
    }
    bool waitEntered(int count, std::chrono::milliseconds within)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, within, [&] { return entered >= count; });
    }
    void release()
    {
        std::lock_guard lock(mutex);
        released = true;
        changed.notify_all();
    }
    void hold()
    {
        std::lock_guard lock(mutex);
        released = false;
    }
    int enteredSoFar()
    {
        std::lock_guard lock(mutex);
        return entered;
    }
};

// Releases the read after WatchdogSeconds unless stopped first; stop()
// says whether it had to.
class Watchdog
{
public:
    explicit Watchdog(HeldRead &read)
        : m_thread([this, &read] {
              const auto until = Clock::now() + std::chrono::seconds(WatchdogSeconds);
              while (!m_done && Clock::now() < until) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(20));
              }
              if (!m_done) {
                  m_fired = true;
                  read.release();
              }
          })
    {
    }
    bool stop()
    {
        m_done = true;
        m_thread.join();
        return m_fired;
    }

private:
    std::atomic<bool> m_done{false};
    std::atomic<bool> m_fired{false};
    std::thread m_thread;
};

// A stick root whose kept folder holds one rekordbox entry with its Engine
// twin, so that the listing reads the entry's record.
void makeStick(const fs::path &root)
{
    const fs::path rekordboxDir = infrastructure::paths::stickKeptRekordboxAnalysisDir(root);
    const fs::path engineDir = infrastructure::paths::stickKeptEngineAnalysisDir(root);
    fs::create_directories(rekordboxDir);
    fs::create_directories(engineDir);
    fs::create_directories(root / "PIONEER");
    touch(rekordboxDir / "t.tsv.gz");
    touch(rekordboxDir / "t.seabass.tsv");
    touch(engineDir / "t.tsv");
}

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    require(dir.isValid(), "a temporary folder");
    const fs::path root = pathFromUtf8(dir.path().toStdString()) / "stick";
    makeStick(root);
    const QString rekordboxPath = QString::fromStdString(pathToUtf8(root / "PIONEER"));
    // The controller warms only a stick it has an id for: without one the
    // warm returns before any read, and case 2 would prove nothing.
    require(!gui::EditSessionRegistry::instance()->libraryIdForPath(rekordboxPath).isEmpty(),
            "the stick has an id: " + rekordboxPath.toStdString());

    HeldRead read;
    gui::setKeptRecordReadHookForTesting([&read](const fs::path &) { read.enter(); });

    // 1. A cancelled listing reads no record.
    {
        read.hold();
        Watchdog watchdog(read);
        application::CancellationToken cancel;
        cancel.cancel();
        bool threw = false;
        try {
            gui::relistKeptAnalysisNames("quit-test-stick", root, &cancel);
        } catch (const std::exception &) {
            threw = true;
        }
        require(!watchdog.stop(), "1: a cancelled listing went on to read a record and was held there");
        require(read.enteredSoFar() == 0, "1: a cancelled listing read no record");
        require(threw, "1: a cancelled listing says it stopped");
        std::cout << "case 1 (a listing told to stop reads no record) OK\n";
    }

    // 2. The controller goes while its warm is held in the read.
    {
        read.hold();
        auto *controller = new gui::OriginalAnalysisController;
        controller->warmKeptCounts(rekordboxPath, QString());
        require(read.waitEntered(1, seabass::tests::HangLimit), "2: the warm reached the record's read");
        Watchdog watchdog(read);
        const auto start = Clock::now();
        delete controller;
        const double took = secondsSince(start);
        require(!watchdog.stop(), "2: the controller's end waited for the held read: " + std::to_string(took)
                                      + " s, until the watchdog released it");
        require(took < 2.0, "2: the controller's end took " + std::to_string(took) + " s");
        read.release();
        require(gui::AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit), "2: the warm ended once released");
        std::cout << "case 2 (the controller's end does not wait for a read that does not return, " << took
                  << " s) OK\n";
    }

    // 2b. A count held as well as a warm: one moment for both. The count
    //     lists the names afresh only when none are known for the stick.
    {
        read.hold();
        gui::forgetKeptAnalysisNames(
            gui::EditSessionRegistry::instance()->libraryIdForPath(rekordboxPath).toStdString());
        const int before = read.enteredSoFar();
        auto *controller = new gui::OriginalAnalysisController;
        controller->refreshKeptCount(rekordboxPath, QString(), QStringLiteral("Any"));
        controller->warmKeptCounts(rekordboxPath, QString());
        require(read.waitEntered(before + 2, seabass::tests::HangLimit), "2b: the count and the warm reached the record's read");
        Watchdog watchdog(read);
        const auto start = Clock::now();
        delete controller;
        const double took = secondsSince(start);
        require(!watchdog.stop(), "2b: the controller's end waited for the held reads: " + std::to_string(took) + " s");
        require(took < 1.5, "2b: the count and the warm were given a moment each: " + std::to_string(took) + " s");
        read.release();
        require(gui::AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit), "2b: both ended once released");
        std::cout << "case 2b (a held count and a held warm share the one moment, " << took << " s) OK\n";
    }

    // 2c, 2d. The stick goes while its libraries are read. What was
    //         forgotten with it is not listed again by the reader.
    read.release();
    fs::create_directories(root / "PIONEER" / "rekordbox");
    touch(root / "PIONEER" / "rekordbox" / "export.pdb");
    for (const bool warm : {true, false}) {
        const std::string which = warm ? "2c: the warm" : "2d: the count";
        const QString libraryId = gui::EditSessionRegistry::instance()->libraryIdForPath(rekordboxPath);
        const auto known = [&] {
            return gui::keptOriginalFromCache(libraryId.toStdString(), root, "any") != gui::KeptOriginal::Unknown;
        };
        gui::forgetKeptAnalysisNames(libraryId.toStdString());
        HeldRead libraries;
        gui::LibraryCatalogCache cache(
            gui::LibraryCatalogCache::ScanFn([&libraries](const std::string &, const std::string &, application::ProgressReporter &,
                                                          application::CancellationToken) {
                libraries.enter();
                return std::vector<domain::Track>{};
            }),
            [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; });
        gui::LibraryCatalogCache::setInstanceForTesting(&cache);
        {
            gui::OriginalAnalysisController controller;
            gui::MediaController media;
            gui::EditSessionRegistry::instance()->setMediaController(&media);
            if (warm) {
                controller.warmKeptCounts(rekordboxPath, QString());
            } else {
                controller.refreshKeptCount(rekordboxPath, QString(), QStringLiteral("Any"));
            }
            require(libraries.waitEntered(1, seabass::tests::HangLimit), which + " reads the libraries");
            require(known(), which + " listed the names first");
            emit media.stickRemoved(libraryId, QStringLiteral("STICK"));
            require(!known(), which + ": the names go with the stick");
            libraries.release();
            require(gui::AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit), which + " ends");
            require(!known(), which + " does not bring the names back");
            gui::EditSessionRegistry::instance()->setMediaController(nullptr);
        }
        gui::LibraryCatalogCache::setInstanceForTesting(nullptr);
        std::cout << "case " << which << " of a stick that went brings nothing back OK\n";
    }

    // 3. Shutting down: no wait at all.
    {
        read.hold();
        const int before = read.enteredSoFar();
        auto *controller = new gui::OriginalAnalysisController;
        controller->warmKeptCounts(rekordboxPath, QString());
        require(read.waitEntered(before + 1, seabass::tests::HangLimit), "3: the warm reached the record's read");
        gui::AsyncWorkers::instance().beginShutdown();
        Watchdog watchdog(read);
        const auto start = Clock::now();
        delete controller;
        const double took = secondsSince(start);
        require(!watchdog.stop(), "3: the controller's end waited for the held read while shutting down: "
                                      + std::to_string(took) + " s");
        require(took < 0.5, "3: the controller's end while shutting down took " + std::to_string(took) + " s");
        read.release();
        require(gui::AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit), "3: the warm ended once released");
        std::cout << "case 3 (no wait once the app is shutting down, " << took << " s) OK\n";
    }
    gui::setKeptRecordReadHookForTesting({});
    return 0;
}
