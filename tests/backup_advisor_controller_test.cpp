// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// BackupAdvisorController::forget() against steps in every state, through
// the fingerprint reader seam: a fake that blocks until the test releases
// it, or until the step's token is cancelled, so "while the step runs" is
// a state the test holds rather than a race it hopes to hit.
//
// - A stick forgotten while its first step is queued is never read, and
//   never appears in the advice.
// - A stick forgotten while its first step runs does not come back when
//   that step lands.
// - A stick forgotten while its second (Cues) step waits on the cue pass
//   has that step cancelled: the wait ends at once rather than after the
//   pass.
// - An Engine-only stick (a copy of the fixture's Engine Library) through
//   the real reader: its first step knows its cues from the catalog, so
//   no Cues step follows (no m.db opened read-write, no audio file
//   probed over USB) and its advice stands on the first read.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QString>

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "domain/library_fingerprint.hpp"
#include "domain/track.hpp"
#include "gui/backup_advisor_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/library_fingerprint_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::application::CancellationToken;
using seabass::domain::LibraryFingerprint;
using seabass::gui::BackupAdvisorController;
using seabass::gui::FingerprintPass;

namespace
{

LibraryFingerprint someLibrary(bool cuesKnown, int trackCount = 20)
{
    std::vector<seabass::domain::Track> tracks;
    for (int i = 0; i < trackCount; ++i) {
        seabass::domain::Track track;
        track.title = "Title " + std::to_string(i);
        track.artist = "Artist";
        track.durationSeconds = 200 + i;
        tracks.push_back(track);
    }
    return seabass::domain::fingerprintLibrary(tracks, cuesKnown);
}

// The fake reader. Each (stick, pass) either answers at once or, when
// held, blocks until released or until its token is cancelled. Counts its
// calls and records how each held call ended.
struct FakeReader
{
    std::mutex mutex;
    std::condition_variable cv;
    std::map<QString, int> calls;              // by "rekordboxPath|pass"
    std::map<QString, bool> held;              // same key: block when true
    std::map<QString, bool> entered;           // a held call is waiting
    std::map<QString, bool> endedByCancel;     // how a held call ended
    std::map<QString, std::chrono::milliseconds> cancelLatency;

    static QString key(const QString &path, FingerprintPass pass)
    {
        return path + (pass == FingerprintPass::Tracks ? QStringLiteral("|tracks") : QStringLiteral("|cues"));
    }

    std::optional<LibraryFingerprint> read(const QString &rekordboxPath, FingerprintPass pass, CancellationToken cancel)
    {
        const QString k = key(rekordboxPath, pass);
        std::unique_lock<std::mutex> lock(mutex);
        ++calls[k];
        if (held[k]) {
            entered[k] = true;
            cv.notify_all();
            // A deadline so a missing cancel fails the test rather than
            // hanging it.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (held[k] && !cancel.cancelled() && std::chrono::steady_clock::now() < deadline) {
                cv.wait_for(lock, std::chrono::milliseconds(5));
            }
            endedByCancel[k] = cancel.cancelled();
            cv.notify_all();
        }
        if (cancel.cancelled()) {
            return std::nullopt;
        }
        // A rekordbox stick: the first step does not know its cues yet.
        return someLibrary(pass == FingerprintPass::Cues);
    }

    void waitEntered(const QString &k)
    {
        std::unique_lock<std::mutex> lock(mutex);
        const bool ok = cv.wait_for(lock, std::chrono::seconds(10), [&] { return entered[k]; });
        assert(ok && "the held step started");
        (void)ok;
    }

    void release(const QString &k)
    {
        std::lock_guard<std::mutex> lock(mutex);
        held[k] = false;
        cv.notify_all();
    }

    bool hasEntered(const QString &k)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return entered[k];
    }

    int callCount(const QString &k)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return calls[k];
    }
};

void waitUntilIdle(BackupAdvisorController &controller)
{
    QElapsedTimer timer;
    timer.start();
    while (controller.busy()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        assert(timer.elapsed() < 20000 && "the advisor drains its queue");
    }
}

struct Stick
{
    QString mountPoint;
    QString pioneer;
};

Stick makeStick(const fs::path &root, const char *name)
{
    const fs::path mount = root / name;
    fs::create_directories(mount);
    // Paths that name no catalog: the cache's prefetch, started by the
    // first step, fails in the background and caches nothing.
    return {QString::fromStdString(seabass::pathToUtf8(mount)),
            QString::fromStdString(seabass::pathToUtf8(mount / "PIONEER"))};
}

void wire(BackupAdvisorController &controller, FakeReader &fake)
{
    controller.setFingerprintReaderForTesting(
        [&fake](const QString &rekordboxPath, const QString &, FingerprintPass pass, CancellationToken cancel) {
            return fake.read(rekordboxPath, pass, std::move(cancel));
        });
}

void forgetWhileFactsQueuedOrRunning(const fs::path &root)
{
    FakeReader fake;
    BackupAdvisorController controller;
    wire(controller, fake);
    const Stick a = makeStick(root, "queued_a");
    const Stick b = makeStick(root, "queued_b");
    const Stick c = makeStick(root, "queued_c");
    const QString aTracks = FakeReader::key(a.pioneer, FingerprintPass::Tracks);
    const QString bTracks = FakeReader::key(b.pioneer, FingerprintPass::Tracks);
    fake.held[aTracks] = true;

    controller.assess(QStringLiteral("A"), a.mountPoint, a.pioneer, QString());
    controller.assess(QStringLiteral("B"), b.mountPoint, b.pioneer, QString());
    controller.assess(QStringLiteral("C"), c.mountPoint, c.pioneer, QString());
    fake.waitEntered(aTracks);
    assert(controller.pending().contains(b.mountPoint) && "B's first step is queued behind A's");

    // B while its first step is queued, A while its first step runs.
    controller.forget(b.mountPoint);
    assert(!controller.pending().contains(b.mountPoint) && "B's queued step is gone");
    controller.forget(a.mountPoint);
    fake.release(aTracks);
    waitUntilIdle(controller);

    assert(fake.callCount(bTracks) == 0 && "a stick forgotten while queued is never read");
    const QVariantMap advice = controller.advice();
    assert(!advice.contains(b.mountPoint) && "and never appears in the advice");
    assert(!advice.contains(a.mountPoint) && "a stick forgotten while its step ran does not come back");
    assert(advice.contains(c.mountPoint) && "the stick nobody forgot is advised, and A is not among its peers");
    assert(!controller.busy() && controller.pending().isEmpty());
    std::cout << "forget() while the first step is queued or running: the stick never comes back OK\n";
}

void forgetCancelsTheCuesStep(const fs::path &root)
{
    FakeReader fake;
    BackupAdvisorController controller;
    wire(controller, fake);
    const Stick a = makeStick(root, "cues_a");
    const QString aCues = FakeReader::key(a.pioneer, FingerprintPass::Cues);
    fake.held[aCues] = true;

    controller.assess(QStringLiteral("A"), a.mountPoint, a.pioneer, QString());
    // The first step answers with cues unknown, so a Cues step follows
    // and waits (the fake holds it, as the cue pass would).
    QElapsedTimer timer;
    timer.start();
    while (!fake.hasEntered(aCues)) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        assert(timer.elapsed() < 10000 && "the Cues step started");
    }
    assert(controller.advice().contains(a.mountPoint) && controller.busy());

    timer.restart();
    controller.forget(a.mountPoint);
    waitUntilIdle(controller);
    const qint64 elapsed = timer.elapsed();
    {
        // The advisor lets go of the step at once (docs/async-requests.md)
        // and the step's own read stops a moment later, at its next look
        // at the token; waited for here, since the check is that it was
        // told, not that it had already listened.
        std::unique_lock<std::mutex> lock(fake.mutex);
        fake.cv.wait_for(lock, std::chrono::seconds(5), [&] { return fake.endedByCancel.count(aCues) > 0; });
        assert(fake.endedByCancel[aCues] && "forget() cancels the Cues step it is running");
    }
    assert(elapsed < 5000 && "and the advisor is free again at once, not after the pass");
    assert(!controller.advice().contains(a.mountPoint));
    std::cout << "forget() cancels a running Cues step (" << elapsed << " ms to idle) OK\n";
}

void engineOnlyStickNeedsNoCuesStep(const fs::path &root, const fs::path &fixture)
{
    const fs::path mount = root / "engine_only";
    fs::create_directories(mount);
    fs::copy(fixture / "engine", mount / "Engine Library", fs::copy_options::recursive);
    const QString mountPoint = QString::fromStdString(seabass::pathToUtf8(mount));
    const QString engine = QString::fromStdString(seabass::pathToUtf8(mount / "Engine Library"));

    std::mutex mutex;
    std::map<FingerprintPass, int> passes;
    BackupAdvisorController controller;
    controller.setFingerprintReaderForTesting(
        [&](const QString &rekordboxPath, const QString &enginePath, FingerprintPass pass, CancellationToken cancel) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                ++passes[pass];
            }
            return seabass::gui::readLibraryFingerprint(rekordboxPath, enginePath, pass, std::move(cancel));
        });
    controller.assess(QStringLiteral("ENGINE"), mountPoint, QString(), engine);
    waitUntilIdle(controller);
    std::lock_guard<std::mutex> lock(mutex);
    std::cout << "  Engine-only insert: " << passes[FingerprintPass::Tracks] << " Tracks step(s), "
              << passes[FingerprintPass::Cues] << " Cues step(s)\n";
    assert(passes[FingerprintPass::Tracks] == 1 && "the first step read the stick: the precondition");
    assert(passes[FingerprintPass::Cues] == 0 && "an Engine-only stick's insert enqueues no Cues step");
    assert(controller.advice().contains(mountPoint) && "advised on the first read");
    std::cout << "an Engine-only stick is fingerprinted from its catalog alone, no Cues step OK\n";
}

// Backed up, then changed by a player without a clock, which dates what it
// writes to 1 January 2017: no update from the backup is offered (#657).
void aPlayerWithoutAClock(const fs::path &root)
{
    const fs::path mount = root / "no_clock";
    const fs::path database = mount / "PIONEER" / "rekordbox" / "export.pdb";
    const auto write = [&database](char content) {
        fs::create_directories(database.parent_path());
        std::ofstream(database, std::ios::binary) << std::string(4096, content);
    };
    write('a');
    seabass::application::BackupStickOptions options;
    options.stickRoot = mount;
    options.archivePath = root / "no_clock_backups" / "GIG.zip";
    options.stickLabel = "GIG";
    options.stickIdentifier = "uuid-GIG";
    options.readLibraryFingerprint = [] { return someLibrary(true).serialize(); };
    fs::create_directories(options.archivePath.parent_path());
    assert(seabass::application::BackupStick::execute(options).status
           == seabass::application::BackupOutcomeStatus::Complete);

    const QString mountPoint = QString::fromStdString(seabass::pathToUtf8(mount));
    const auto advisedAt = [&](std::int64_t at) {
        write('b');
        fs::last_write_time(database, seabass::infrastructure::stick_backup::fromUnixSeconds(at));
        BackupAdvisorController controller;
        controller.setFingerprintReaderForTesting([](const QString &, const QString &, FingerprintPass pass, CancellationToken) {
            return std::optional(someLibrary(pass == FingerprintPass::Cues, 19));
        });
        controller.setBackupDirectory(QString::fromStdString(seabass::pathToUtf8(options.archivePath.parent_path())));
        controller.assess(QStringLiteral("GIG"), mountPoint, QString::fromStdString(seabass::pathToUtf8(mount / "PIONEER")),
                          QString());
        waitUntilIdle(controller);
        const QVariantMap advice = controller.advice().value(mountPoint).toMap();
        return advice.value("state").toString() + QStringLiteral(" ")
            + advice.value("updateSource").toMap().value("kind").toString();
    };
    assert(advisedAt(1'483'272'000) == QStringLiteral("outdated none"));
    // With a date that can be right, the older one of the two is offered it.
    assert(advisedAt(1'500'000'000) == QStringLiteral("behind-backup disk-backup"));
    std::cout << "a player without a clock: nothing is offered OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: backup_advisor_controller_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    QCoreApplication app(argc, argv);
    const fs::path root = seabass::testing::scratchRoot() / "backup_advisor_controller_test";
    fs::remove_all(root);
    fs::create_directories(root);

    forgetWhileFactsQueuedOrRunning(root);
    forgetCancelsTheCuesStep(root);
    engineOnlyStickNeedsNoCuesStep(root, seabass::pathFromUtf8(argv[1]));
    aPlayerWithoutAClock(root);

    seabass::gui::LibraryCatalogCache::instance().waitUntilPrefetchIdle();
    fs::remove_all(root);
    std::cout << "All backup_advisor_controller tests passed.\n";
    return 0;
}
