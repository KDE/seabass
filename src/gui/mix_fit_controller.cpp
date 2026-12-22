// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/mix_fit_controller.hpp"

#include <QFileInfo>
#include <QPointer>
#include <QThread>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "application/path_key.hpp"
#include "gui/analysis_resources.hpp"
#include "gui/detached_write.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/future_result.hpp"
#include "gui/listen_passes.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/mix_fit_listen.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/local/mix_cache.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"

namespace seabass::gui
{

namespace
{

// How long the end of a pass waits for another writer to let go of the
// stick write lock before it gives up keeping what it measured: one
// outside this process (the command line, say), which the edit lock the
// pass holds does not keep off the stick write lock, or one inside it,
// which only the page's modal dialog keeps from starting (see the
// header).
constexpr std::chrono::seconds FinalSaveWaitsFor{10};
constexpr std::chrono::milliseconds FinalSaveLooksEvery{250};

// The cache written under a lock of this process for the file (two
// controllers on one stick would otherwise rename each other's temporary
// file) and the stick write lock for this write alone: taken, the file
// written beside and renamed over (durable_file_write), let go.
MixFitController::SaveOutcome saveWithLocks(infrastructure::local::MixCache &cache, const std::string &stickRoot)
{
    static std::mutex fileLock;
    const std::lock_guard<std::mutex> guard(fileLock);
    try {
        const infrastructure::backup::StickWriteLock lock(pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(
            infrastructure::backup::backupDirForStickRoot(stickRoot))));
        return cache.save() ? MixFitController::SaveOutcome::Saved : MixFitController::SaveOutcome::Failed;
    } catch (const infrastructure::backup::StickBusyError &) {
        return MixFitController::SaveOutcome::StickBusy;
    } catch (const std::exception &) {
        // The lock file could not be made: a stick that cannot be written.
        return MixFitController::SaveOutcome::Failed;
    }
}

using Candidate = MixFitController::Candidate;
using Landing = MixFitController::Landing;
using Ended = MixFitController::Ended;
using Tell = std::function<void(const std::string &, Landing, std::optional<musicanalyze::experimental::MixMeasures>)>;
using TellPhase = std::function<void(bool)>;
using TellStart = std::function<void(const std::string &)>;

struct PassInput
{
    MixFitController::Library library;
    std::vector<Candidate> toDo;
    MixFitController::GridReader grids;
    MixFitController::Listener listener;
    MixFitController::Saver saver;
    std::chrono::milliseconds interval{};
    int jobs = 1;
};

// The pass itself, on the writes' pool. Owns all it uses.
Ended runPass(const PassInput &in, const std::shared_ptr<MixFitController::Shared> &shared, const Tell &tell,
              const TellPhase &tellPhase, const TellStart &tellStart)
{
    using Clock = std::chrono::steady_clock;
    application::CancellationToken cancel = shared->cancel;
    infrastructure::local::MixCache cache(in.library.stickRoot);
    std::mutex keeping;
    bool stored = false;
    bool saveFailed = false;
    Clock::time_point lastSaved = Clock::now();
    // A copy of the cache taken under the lock, written outside it.
    const auto saveCopy = [&]() {
        std::optional<infrastructure::local::MixCache> copy;
        {
            const std::lock_guard<std::mutex> lock(keeping);
            copy.emplace(cache);
        }
        return in.saver(*copy, in.library.stickRoot);
    };
    // A stick pulled whose mount folder stays behind is an empty folder:
    // its library and none of the pass's files are there. Asked before
    // every save, so nothing is pruned for it and no Seabass folder is
    // made on the computer's own disk; it ends the pass as a pulled stick.
    const auto stickThere = [&]() {
        std::error_code error;
        if (!std::filesystem::is_directory(pathFromUtf8(in.library.libraryPath), error)) {
            return false;
        }
        for (const Candidate &c : in.toDo) {
            if (std::filesystem::exists(pathFromUtf8(c.filePath), error)) {
                return true;
            }
        }
        return false;
    };
    const auto mayWrite = [&]() {
        if (shared->stickGone || shared->abandoned) {
            return false;
        }
        if (!stickThere()) {
            shared->stickGone = true;
            cancel.cancel();
            return false;
        }
        return true;
    };
    Ended ended;
    try {
        for (std::size_t from = 0; from < in.toDo.size() && !cancel.cancelled(); from += MixFitController::GridBatch) {
            const std::vector<Candidate> batch(
                in.toDo.begin() + static_cast<std::ptrdiff_t>(from),
                in.toDo.begin() + static_cast<std::ptrdiff_t>(std::min(in.toDo.size(), from + MixFitController::GridBatch)));
            tellPhase(true);
            MixFitController::Grids found;
            try {
                found = in.grids(in.library, batch, cancel);
            } catch (const application::OperationCancelled &) {
                break;
            } catch (const std::exception &e) {
                ended = {Ended::How::GridsUnreadable, e.what()};
                break;
            }
            tellPhase(false);
            std::atomic<std::size_t> next{0};
            const auto work = [&]() {
                for (;;) {
                    const std::size_t index = next.fetch_add(1);
                    if (index >= batch.size() || cancel.cancelled()) {
                        return;
                    }
                    // Nothing may leave a thread's function: a throw there
                    // ends the process. One track's trouble is that track's.
                    try {
                        const Candidate &c = batch[index];
                        tellStart(c.filePath);
                        std::optional<musicanalyze::experimental::MixMeasures> measures;
                        {
                            const std::lock_guard<std::mutex> lock(keeping);
                            measures = cache.lookup(c.filePath);
                        }
                        // Measured meanwhile (another pass, another
                        // computer): not decoded again.
                        if (measures) {
                            tell(c.filePath, Landing::Measured, std::move(measures));
                            continue;
                        }
                        const auto grid = found.find(c.filePath);
                        if (grid == found.end()) {
                            tell(c.filePath, Landing::NoGrid, std::nullopt);
                            continue;
                        }
                        if (grid->second.empty()) {
                            tell(c.filePath, Landing::Unreadable, std::nullopt);
                            continue;
                        }
                        // The file as it was before it was decoded: what is
                        // measured belongs to that, and to nothing changed
                        // meanwhile.
                        const auto stamp = infrastructure::local::MixCache::stampOf(c.filePath);
                        try {
                            measures = in.listener(c, grid->second, cancel);
                        } catch (const application::OperationCancelled &) {
                            return;
                        } catch (const std::exception &) {
                            measures.reset();
                        }
                        if (!measures || !stamp || infrastructure::local::MixCache::stampOf(c.filePath) != stamp) {
                            tell(c.filePath, Landing::Unreadable, std::nullopt);
                            continue;
                        }
                        bool due = false;
                        {
                            const std::lock_guard<std::mutex> lock(keeping);
                            cache.store(c.filePath, *measures, *stamp);
                            stored = true;
                            // One worker takes the save that is due.
                            due = !saveFailed && Clock::now() - lastSaved >= in.interval;
                            if (due) {
                                lastSaved = Clock::now();
                            }
                        }
                        tell(c.filePath, Landing::Measured, std::move(measures));
                        if (due && mayWrite() && saveCopy() == MixFitController::SaveOutcome::Failed) {
                            const std::lock_guard<std::mutex> lock(keeping);
                            saveFailed = true;
                            cancel.cancel();
                        }
                    } catch (...) {
                    }
                }
            };
            const int workers = std::clamp<int>(in.jobs, 1, std::max<int>(1, static_cast<int>(batch.size())));
            if (workers == 1) {
                work();
            } else {
                // Each worker a thread of its own: the Qt Multimedia decoder
                // runs an event loop in the thread that reads it.
                std::vector<std::unique_ptr<QThread>> threads;
                for (int w = 0; w < workers; ++w) {
                    threads.emplace_back(QThread::create(work));
                    threads.back()->start();
                }
                for (const auto &thread : threads) {
                    thread->wait();
                }
            }
        }
        if (saveFailed) {
            return {Ended::How::SaveFailed, {}};
        }
        // What was measured is kept: not on a stick that went, nor for a
        // controller that went (the pass ends at once).
        if (stored && mayWrite()) {
            const Clock::time_point giveUp = Clock::now() + FinalSaveWaitsFor;
            for (;;) {
                const MixFitController::SaveOutcome outcome = saveCopy();
                if (outcome == MixFitController::SaveOutcome::Saved) {
                    break;
                }
                if (outcome == MixFitController::SaveOutcome::Failed) {
                    return {Ended::How::SaveFailed, {}};
                }
                if (Clock::now() >= giveUp || !mayWrite()) {
                    return {Ended::How::NotKept, {}};
                }
                std::this_thread::sleep_for(FinalSaveLooksEvery);
            }
        }
    } catch (const std::exception &e) {
        return {Ended::How::Failed, e.what()};
    } catch (...) {
        return {Ended::How::Failed, {}};
    }
    if (ended.how == Ended::How::Done && cancel.cancelled()) {
        ended.how = Ended::How::Cancelled;
    }
    return ended;
}

}  // namespace

MixFitController::Grids MixFitController::libraryGrids(const Library &library,
                                                       const std::vector<Candidate> &candidates,
                                                       const application::CancellationToken &cancel)
{
    Grids grids;
    if (library.format == "engine") {
        std::vector<std::string> ids;
        std::map<std::string, std::string> fileOf;
        for (const Candidate &c : candidates) {
            ids.push_back(c.sourceId);
            fileOf[c.sourceId] = c.filePath;
        }
        std::string error;
        std::vector<std::string> unreadable;
        auto read = infrastructure::engine::readBeatGrids(
            library.libraryPath, ids, [&cancel] { return cancel.cancelled(); }, &error, &unreadable);
        // The library could not be opened (it kept changing while it was
        // copied, or is locked): that is not every track having no grid.
        if (!error.empty()) {
            throw std::runtime_error(error);
        }
        cancel.throwIfCancelled();
        for (auto &[id, beats] : read) {
            if (!beats.empty()) {
                grids[fileOf[id]] = std::move(beats);
            }
        }
        for (const std::string &id : unreadable) {
            grids[fileOf[id]] = {};
        }
        return grids;
    }
    // The source a browsed backup's analysis files are read through as
    // well as a stick's.
    const auto source = infrastructure::rekordbox::anlzSourceForPioneerRoot(library.libraryPath);
    if (!source) {
        throw std::runtime_error("the analysis files cannot be read");
    }
    for (const Candidate &c : candidates) {
        cancel.throwIfCancelled();
        if (c.analysisFile.empty()) {
            continue;
        }
        try {
            std::vector<domain::Beat> beats =
                infrastructure::rekordbox::readTrackAnalysis(*source, c.analysisFile, false).beats;
            if (!beats.empty()) {
                grids[c.filePath] = std::move(beats);
            }
        } catch (const std::exception &) {
            // This track's analysis file cannot be read: it has no grid.
        }
    }
    return grids;
}

MixFitController::MixFitController(QObject *parent)
    : QObject(parent),
      m_grids(libraryGrids),
      m_listener([](const Candidate &c, const std::vector<domain::Beat> &beats,
                    const application::CancellationToken &cancel) {
          return listenForMix(c.filePath, beats, cancel, c.durationSeconds);
      }),
      m_saver(saveWithLocks),
      m_jobs(listenJobsFor(cpuCores(), QThread::idealThreadCount())),
      m_load(this, [] {})
{
    connect(&StickEvents::instance(), &StickEvents::stickGone, this, &MixFitController::onStickGone);
    connect(&m_passWatcher, &QFutureWatcher<Ended>::finished, this, &MixFitController::passEnded);
    // The window learns when a pass is stopping.
    connect(this, &MixFitController::busyChanged, this, [this]() {
        if (m_passKey != 0) {
            ListenPasses::instance()->setStopping(m_passKey, m_stopping);
        }
    });
}

MixFitController::~MixFitController()
{
    if (m_running && m_shared) {
        // Ended on its own, with no final save, and its hold given back
        // when it has returned: the window does not wait for it.
        m_shared->abandoned = true;
        m_shared->cancel.cancel();
        disconnect(&m_passWatcher, nullptr, this, nullptr);
        // Still a pass to the window until its hold is given back, with
        // nothing to cancel: it is stopping already.
        const int key = m_passKey;
        ListenPasses::instance()->forgetCancel(key);
        ListenPasses::instance()->setStopping(key, true);
        // Told it ended only once its hold is given back: before, the
        // window would count the hold as another write still running.
        finishWriteDetached(m_passWatcher.future(), m_hold.handOver(), {},
                            [key]() { ListenPasses::instance()->remove(key); });
    }
}

int MixFitController::listenJobsFor(CpuCores cores, int threads)
{
    return std::min(analysisJobsFor(cores, threads), ListenJobsAtMost);
}

void MixFitController::setSourcesForTesting(GridReader grids, Listener listener, int jobs)
{
    m_grids = std::move(grids);
    m_listener = std::move(listener);
    m_jobs = jobs;
}

void MixFitController::setSaverForTesting(Saver saver)
{
    m_saver = std::move(saver);
}

void MixFitController::setSaveIntervalForTesting(std::chrono::milliseconds interval)
{
    m_saveInterval = interval;
}

void MixFitController::setHoldAcquireForTesting(std::function<std::optional<DirectWriteHold::Refusal>()> acquire)
{
    m_holdAcquireForTesting = std::move(acquire);
}

QString MixFitController::unavailableReason() const
{
    if (m_library.stickRoot.empty()) {
        return QStringLiteral("No stick has been read.");
    }
    if (m_library.browsedBackup) {
        return QStringLiteral("This is a backup being browsed: its tracks are not here to listen to.");
    }
    // A cache keyed by paths below the root: the root of the computer's
    // own filesystem gives no stick to key them by.
    if (m_library.stickRoot == "/" || application::normalizedPathKey(m_library.stickRoot).empty()) {
        return QStringLiteral("This library is not on a stick of its own: nothing could be kept for it.");
    }
    return {};
}

int MixFitController::minutesToListen() const
{
    const double speedUp = 1.0 + 0.5 * (std::clamp(m_jobs, 1, ListenJobsAtMost) - 1);
    const double seconds = m_unmeasuredCount * ListenSecondsPerTrackAlone / speedUp;
    return std::max(1, static_cast<int>(std::ceil(seconds / 60.0)));
}

void MixFitController::setProblem(const QString &problem)
{
    if (problem != m_problem) {
        m_problem = problem;
        emit problemChanged();
    }
}

void MixFitController::bumpMeasures()
{
    ++m_measuresRevision;
    emit measuresChanged();
}

void MixFitController::identify(Library &library) const
{
    // The stick by its identity, not its mount: another stick at the same
    // place is another stick. Asked only once the panel is shown.
    if (!m_active || library.stickRoot.empty()) {
        return;
    }
    if (library.stickIdentity.isEmpty()) {
        library.stickIdentity = EditSessionRegistry::instance()->probeStickIdentity(QString::fromStdString(library.stickRoot)).id;
    }
    if (library.libraryId.isEmpty()) {
        library.libraryId = EditSessionRegistry::instance()->libraryIdForPath(QString::fromStdString(library.libraryPath));
    }
}

void MixFitController::setLibrary(Library library, std::vector<Candidate> candidates)
{
    // Asked now, as the scan hands its tracks over: the stick they are of.
    if (library.scannedStrongId.isEmpty() && !library.stickRoot.empty()) {
        library.scannedStrongId =
            EditSessionRegistry::instance()->strongStickIdentityAt(QString::fromStdString(library.stickRoot));
    }
    identify(library);
    const bool sameStick = library.stickRoot == m_library.stickRoot && library.stickIdentity == m_library.stickIdentity;
    if (!sameStick) {
        // Another stick, or another at the same place: what was said of the
        // last one goes, and a pass of it is stopped and heard no more.
        ++m_generation;
        if (m_running && m_shared) {
            // Nothing more of the old stick is written: the stick at this
            // place may be another one now.
            m_shared->abandoned = true;
            m_shared->cancel.cancel();
            m_stopping = true;
            emit busyChanged();
        }
        m_progressDone = 0;
        m_progressTotal = 0;
        m_currentTrack.clear();
        m_readingGrids = false;
        emit progressChanged();
        setProblem({});
    }
    m_library = std::move(library);
    m_candidates = std::move(candidates);
    reload();
}

void MixFitController::activate()
{
    if (!m_active) {
        m_active = true;
        identify(m_library);
        reload();
    }
}

void MixFitController::reload(bool keepUntilRead)
{
    // Every file's state from the cache as it is now: a file changed or
    // gone since, or a stick put back, is never answered from memory. After
    // a pass of this stick what it measured stays shown until the cache is
    // read again, rather than the counts dropping to nothing meanwhile.
    if (!keepUntilRead) {
        m_measures.clear();
        m_noGrid.clear();
        m_unreadable.clear();
        if (m_ready) {
            m_ready = false;
            emit readyChanged();
        }
        recount();
    }
    if (!m_active || !available()) {
        if (!available()) {
            m_ready = true;
            emit readyChanged();
        }
        bumpMeasures();
        return;
    }
    // Looked up off this thread: every entry costs a stat of its file.
    const QString stickRoot = QString::fromStdString(m_library.stickRoot);
    std::vector<std::string> files;
    files.reserve(m_candidates.size());
    for (const Candidate &c : m_candidates) {
        files.push_back(c.filePath);
    }
    const std::uint64_t generation = m_generation;
    m_load.restart(stickRoot, stickRoot,
                   [root = m_library.stickRoot, files = std::move(files)](application::CancellationToken cancel) {
                       Loaded loaded;
                       const infrastructure::local::MixCache cache(root);
                       for (const std::string &file : files) {
                           cancel.throwIfCancelled();
                           if (auto m = cache.lookup(file)) {
                               loaded.measures.emplace(file, std::move(*m));
                           }
                       }
                       return loaded;
                   },
                   {[this, generation](Loaded &&loaded) {
                        if (generation != m_generation) {
                            return;
                        }
                        m_measures.clear();
                        for (auto &[file, measures] : loaded.measures) {
                            m_measures[file] = std::move(measures);
                        }
                        recount();
                        m_ready = true;
                        emit readyChanged();
                        bumpMeasures();
                    },
                    // Unread, the cache is as good as empty: what it held is
                    // measured again if asked.
                    [this, generation](const QString &) {
                        if (generation == m_generation) {
                            m_ready = true;
                            emit readyChanged();
                        }
                    },
                    [] {}});
}

const musicanalyze::experimental::MixMeasures *MixFitController::measuresFor(const std::string &filePath) const
{
    const auto found = m_measures.find(filePath);
    return found == m_measures.end() ? nullptr : &found->second;
}

void MixFitController::recount()
{
    int measured = 0;
    int unmeasured = 0;
    int noGrid = 0;
    int unreadable = 0;
    for (const Candidate &c : m_candidates) {
        if (m_measures.count(c.filePath) > 0) {
            ++measured;
        } else if (m_noGrid.count(c.filePath) > 0) {
            ++noGrid;
        } else if (m_unreadable.count(c.filePath) > 0) {
            ++unreadable;
        } else {
            ++unmeasured;
        }
    }
    if (measured != m_measuredCount || unmeasured != m_unmeasuredCount || noGrid != m_noGridCount
        || unreadable != m_unreadableCount) {
        m_measuredCount = measured;
        m_unmeasuredCount = unmeasured;
        m_noGridCount = noGrid;
        m_unreadableCount = unreadable;
        emit countsChanged();
    }
}

void MixFitController::landed(std::uint64_t generation, const std::string &filePath, Landing landing,
                              const std::optional<musicanalyze::experimental::MixMeasures> &measures)
{
    if (generation != m_generation) {
        return;
    }
    switch (landing) {
    case Landing::Measured:
        if (measures) {
            m_measures[filePath] = *measures;
        }
        break;
    case Landing::NoGrid:
        m_noGrid.insert(filePath);
        break;
    case Landing::Unreadable:
        // Not the file's fault when the stick went from under it.
        if (!(m_shared && m_shared->stickGone)) {
            m_unreadable.insert(filePath);
        }
        break;
    }
    ++m_progressDone;
    emit progressChanged();
    recount();
}

void MixFitController::started(std::uint64_t generation, const std::string &filePath)
{
    if (generation != m_generation) {
        return;
    }
    // The track being worked on, from the moment it is handed out.
    m_currentTrack = QFileInfo(QString::fromUtf8(filePath.data(), static_cast<qsizetype>(filePath.size()))).fileName();
    emit progressChanged();
}

void MixFitController::phase(std::uint64_t generation, bool readingGrids)
{
    if (generation == m_generation && readingGrids != m_readingGrids) {
        m_readingGrids = readingGrids;
        emit progressChanged();
    }
}

void MixFitController::passEnded()
{
    QString thrown;
    Ended ended = takeResult(m_passWatcher, &thrown);
    if (!thrown.isEmpty()) {
        ended = {Ended::How::Failed, thrown.toStdString()};
    }
    const bool stickGone = m_shared && m_shared->stickGone;
    m_hold.release();
    m_running = false;
    ListenPasses::instance()->remove(m_passKey);
    m_passKey = 0;
    m_stopping = false;
    m_readingGrids = false;
    const bool current = m_passGeneration == m_generation;
    m_shared.reset();
    emit busyChanged();
    emit progressChanged();
    if (!current) {
        return;
    }
    if (stickGone) {
        setProblem(QStringLiteral("Listening stopped: the stick was removed. What was kept before is still there."));
    } else if (ended.how == Ended::How::SaveFailed) {
        setProblem(QStringLiteral("Listening stopped: what was measured could not be written to the stick. "
                                  "It may be full or read-only."));
    } else if (ended.how == Ended::How::NotKept) {
        setProblem(QStringLiteral("What was measured could not be kept: another program was writing to the stick."));
    } else if (ended.how == Ended::How::GridsUnreadable) {
        setProblem(QStringLiteral("Listening stopped: the library's beat grids could not be read (%1). Try again in "
                                  "a moment.")
                       .arg(QString::fromStdString(ended.why)));
    } else if (ended.how == Ended::How::Failed) {
        setProblem(QStringLiteral("Listening stopped on an error%1.")
                       .arg(ended.why.empty() ? QString() : QStringLiteral(": ") + QString::fromStdString(ended.why)));
    }
    // What is known is what the cache now holds; the tracks without a grid
    // or unreadable this pass are counted until the library changes, but
    // not when the stick went: what failed as it went, even before it was
    // heard to go, is not the files' fault.
    if (stickGone) {
        m_noGrid.clear();
        m_unreadable.clear();
        recount();
    }
    reload(true);
}

void MixFitController::onStickGone(const QString &mountPoint)
{
    if (!m_running || !m_shared || mountPoint.isEmpty()
        || !application::pathIsAtOrUnder(m_library.stickRoot, pathToUtf8(pathFromQString(mountPoint)))) {
        return;
    }
    m_shared->stickGone = true;
    m_shared->cancel.cancel();
    m_stopping = true;
    emit busyChanged();
}

void MixFitController::listen()
{
    if (m_running || !m_ready || !available()) {
        return;
    }
    // Every start begins with no problem: an early return below (nothing
    // to do, a hold refused silently) must not leave the last one in place.
    setProblem({});
    std::vector<Candidate> toDo;
    for (const Candidate &c : m_candidates) {
        if (m_measures.count(c.filePath) == 0 && m_noGrid.count(c.filePath) == 0
            && m_unreadable.count(c.filePath) == 0) {
            toDo.push_back(c);
        }
    }
    if (toDo.empty()) {
        return;
    }
    // A stick operation: not beside another one, nor beside a save.
    if (EditSessionRegistry::instance()->anyWriting()) {
        setProblem(QStringLiteral("Another task is writing to a stick. Listen when it is done."));
        return;
    }
    // A backup is no write (anyWriting, #342), but listening beside one
    // shares the stick's reads with it: as before, not until it is done.
    // (A restore to a blank drive holds no library, so is no write either.)
    if (EditSessionRegistry::instance()->stickJobRunning()) {
        setProblem(EditSessionRegistry::instance()->runningStickJobSentence()
                   + QStringLiteral(" Listen when it is done."));
        return;
    }
    // Without a library id nothing would be held.
    if (m_library.libraryId.isEmpty()) {
        setProblem(QStringLiteral("This stick cannot be held for listening. Read it again, then listen."));
        return;
    }
    // The stick at the place is the one scanned, or the scan's ids and
    // grids would be read from another one's library.
    m_hold.setActivity(QStringLiteral("matching"));
    const auto refusal = m_holdAcquireForTesting
                             ? m_holdAcquireForTesting()
                             : m_hold.acquire({m_library.libraryId}, QString(), {},
                                              {QString::fromStdString(m_library.stickRoot)}, {m_library.scannedStrongId},
                                              DirectWriteHold::Kind::ExclusiveOfWrites);
    if (refusal) {
        if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setProblem(QStringLiteral("The stick here is not the one that was read. Read it again, then listen."));
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::HeldInProcess) {
            // Main.qml already shows this one, from the directWriteRefused
            // emission; setProblem would say it twice.
        } else {
            setProblem(refusal->isReadOnly()
                           ? QStringLiteral("This stick can only be read here, so nothing could be kept.")
                           : QStringLiteral("This stick is being edited elsewhere. Listen when that is done."));
        }
        return;
    }
    m_progressDone = 0;
    m_progressTotal = static_cast<int>(toDo.size());
    m_currentTrack.clear();
    m_readingGrids = true;
    emit progressChanged();
    m_passGeneration = m_generation;
    m_shared = std::make_shared<Shared>();
    m_stopping = false;

    // Each answer reaches this controller on its thread, through a relay
    // the pass holds; the pass never holds the controller.
    const auto relay = makeMainThreadShared<QObject>();
    const QPointer<MixFitController> self(this);
    const std::uint64_t generation = m_generation;
    const Tell tell = [relay, self, generation](const std::string &file, Landing landing,
                                                std::optional<musicanalyze::experimental::MixMeasures> measures) {
        QMetaObject::invokeMethod(
            relay.get(),
            [self, generation, file, landing, measures = std::move(measures)]() {
                if (self) {
                    self->landed(generation, file, landing, measures);
                }
            },
            Qt::QueuedConnection);
    };
    const TellPhase tellPhase = [relay, self, generation](bool readingGrids) {
        QMetaObject::invokeMethod(
            relay.get(),
            [self, generation, readingGrids]() {
                if (self) {
                    self->phase(generation, readingGrids);
                }
            },
            Qt::QueuedConnection);
    };
    const TellStart tellStart = [relay, self, generation](const std::string &file) {
        QMetaObject::invokeMethod(
            relay.get(),
            [self, generation, file]() {
                if (self) {
                    self->started(generation, file);
                }
            },
            Qt::QueuedConnection);
    };
    PassInput input{m_library, std::move(toDo), m_grids, m_listener, m_saver, m_saveInterval, m_jobs};
    m_running = true;
    m_passKey = ListenPasses::instance()->add([this]() { cancel(); });
    m_passWatcher.setFuture(QtConcurrent::run([input = std::move(input), shared = m_shared, tell, tellPhase, tellStart]() {
        return runPass(input, shared, tell, tellPhase, tellStart);
    }));
    emit busyChanged();
}

void MixFitController::cancel()
{
    if (!m_running || m_stopping || !m_shared) {
        return;
    }
    m_stopping = true;
    m_shared->cancel.cancel();
    emit busyChanged();
}

}  // namespace seabass::gui
