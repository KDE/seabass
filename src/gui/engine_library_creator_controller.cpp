// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "engine_library_creator_controller.hpp"
#include "application/path_key.hpp"
#include "gui/product_names.hpp"

#include "gui/stick_path.hpp"
#include "gui/detached_write.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/stick_events.hpp"
#include "gui/async_request.hpp"
#include "gui/sleep_inhibitor.hpp"

#include <QDebug>
#include <QtConcurrent/QtConcurrentRun>

#include <filesystem>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/library_catalog_cache.hpp"
#include "application/phased_progress.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "application/sync_analysis_policy.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{
EngineLibraryCreatorController::RunForTesting &runForTesting()
{
    static EngineLibraryCreatorController::RunForTesting run;
    return run;
}

// What to do about what the new library got without: the creator refuses a
// stick that has a library, and no Sync puts it in later, so the folder goes
// first (as EngineSchemaChoice says).
QString unreadRemedy()
{
    return QStringLiteral(
        "export your library from rekordbox again, delete the \"Engine Library\" folder on the stick and create the "
        "library again, best before the stick is used on a player: what a player saved in that library goes with "
        "the folder.");
}

// Tracks the new library got without an artist, album or key export.pdb
// holds but could not read (#506), and what to do.
QString namesUnreadText(int tracks)
{
    const QString remedy = unreadRemedy();
    return tracks == 1 ? QStringLiteral("The title, artist, album or key of 1 track could not be read from "
                                        "export.pdb, so the new library has that track without them. To give it "
                                        "those: %1")
                             .arg(remedy)
                       : QStringLiteral("The title, artist, album or key of %1 tracks could not be read from "
                                        "export.pdb, so the new library has those tracks without them. To give them "
                                        "those: %2")
                             .arg(tracks)
                             .arg(remedy);
}

// Tracks the new library got without a cover export.pdb names but could
// not read (#508), and what to do.
QString artworkUnreadText(int tracks)
{
    return (tracks == 1 ? QStringLiteral("The cover of 1 track could not be read from export.pdb, so the new library "
                                         "has that track without one. To give it one: ")
                        : QStringLiteral("The covers of %1 tracks could not be read from export.pdb, so the new "
                                         "library has those tracks without them. To give them those: ")
                              .arg(tracks))
        + unreadRemedy();
}

// Tracks the new library got without cue points or a comment export.pdb
// holds but could not read (#508), and what to do. Cue points: export.pdb's
// analysis path or the analysis file itself, so "from the stick".
QString cuesUnreadText(int tracks)
{
    return (tracks == 1 ? QStringLiteral("The cue points of 1 track could not be read from the stick, so the new "
                                         "library has that track without them. To give it those: ")
                        : QStringLiteral("The cue points of %1 tracks could not be read from the stick, so the new "
                                         "library has those tracks without them. To give them those: ")
                              .arg(tracks))
        + unreadRemedy();
}

QString commentUnreadText(int tracks)
{
    return (tracks == 1 ? QStringLiteral("The comment of 1 track could not be read from export.pdb, so the new "
                                         "library has that track without one. To give it one: ")
                        : QStringLiteral("The comments of %1 tracks could not be read from export.pdb, so the new "
                                         "library has those tracks without them. To give them those: ")
                              .arg(tracks))
        + unreadRemedy();
}
}  // namespace

void EngineLibraryCreatorController::setRunForTesting(RunForTesting run)
{
    runForTesting() = std::move(run);
}

EngineLibraryCreatorController::~EngineLibraryCreatorController()
{
    // A write still running is not abandoned and not waited for: it runs
    // to its end, watched from the application, which gives its lock back
    // then. That is safe here, unlike for a stick backup: the worker owns
    // everything it touches (the path, the schema, a shared reporter) and
    // reaches into nothing of this object. It is not cancelled either:
    // whether the worker has reached the copy to the stick, where stopping
    // is not safe, is something this thread only learns from a signal
    // still in flight. When it ends, the stick list is told to look again,
    // which the page did on writeFinished and cannot any more.
    if (m_busy) {
        const QString stickRoot = stickRootOf(m_rekordboxPath);
        finishWriteDetached(m_watcher.future(), m_writeHold.handOver(), [stickRoot] {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot.toStdString());
            StickEvents::instance().announceStickContentsChanged(stickRoot);
        });
    }
}

EngineLibraryCreatorController::EngineLibraryCreatorController(QObject *parent) : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<EngineLibraryCreationTaskResult>::finished, this,
            &EngineLibraryCreatorController::onCreateFinished);
    // The same stick is back after a pull that stopped a creation before
    // its copy began: the stick is as it was, so it runs again (#232).
    connect(&m_rerun, &PulledTaskRerun::rerunNow, this, [this] {
        if (!m_busy) {
            create(m_rekordboxPath, m_lastSchema, m_lastLabel);
        }
    });
    connect(&m_rerun, &PulledTaskRerun::backWithProblems, this, &EngineLibraryCreatorController::setErrorMessage);
    // A run that had written offers "Carry on" once the same stick is back
    // and checked; the list of what goes is only good while it is offered.
    connect(&m_rerun, &PulledTaskRerun::carryOnChanged, this, [this] {
        if (!m_rerun.carryOnOffered()) {
            m_carryOnRemoves.clear();
            m_carryOnShown.clear();
        }
        emit carryOnChanged();
    });
}

std::shared_ptr<QtProgressReporter> EngineLibraryCreatorController::makeReporter()
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    // One announcement for the whole creation (#58): the task folds the
    // scan, the create and the copy onto one bar (application::
    // PhasedProgress), names each stretch as a phase, and the count only
    // ever goes up. Cancel stays on through the copy as well: a stopped
    // copy takes back what it had put on the stick.
    connect(reporter.get(), &QtProgressReporter::started, this, [this](const QString &label, int total) {
        setCurrentPhase(label);
        emit cancellableChanged();
        setScanProgress(0, total);
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this](const QString &label) {
        setCurrentPhase(label);
        emit cancellableChanged();
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this,
            [this](int current) { setScanProgress(current, m_scanTotal); });
    connect(reporter.get(), &QtProgressReporter::throughputMeasured, this,
            [this](double bytesPerSecond) { setWriteSpeed(bytesPerSecond); });
    // Warnings from the create (a track a playlist refused, with the
    // library's own text) go through qWarning to stderr, where std::cerr
    // output used to land; the summary dialog says it in calm words.
    connect(reporter.get(), &QtProgressReporter::warningRaised, this,
            [](const QString &text) { qWarning("%s", qUtf8Printable(text)); });
    return reporter;
}

bool EngineLibraryCreatorController::cancellable() const
{
    return m_busy && !m_cancel.cancelled();
}

void EngineLibraryCreatorController::cancelWrite()
{
    if (!cancellable()) {
        return;
    }
    m_cancel.cancel();
    emit cancellableChanged();
}

bool EngineLibraryCreatorController::canCarryOn() const
{
    return m_rerun.carryOnOffered() && !m_busy && !m_carryOnLooking;
}

bool EngineLibraryCreatorController::sameStickAsRead() const
{
    auto *registry = EditSessionRegistry::instance();
    const QString now = registry->strongStickIdentityAt(registry->mountPointForPath(m_rekordboxPath));
    return !now.isEmpty() && now == m_strongIdAtRead;
}

// The same stick first, then what the stopped copy left, looked at in a
// worker: a stick that answers slowly must not hold the page up.
void EngineLibraryCreatorController::carryOn()
{
    if (!canCarryOn()) {
        return;
    }
    if (!sameStickAsRead()) {
        setErrorMessage(QStringLiteral("This USB Stick is not the one the library was being created on. Put that "
                                       "stick in to carry on."));
        return;
    }
    m_carryOnLooking = true;
    const quint64 record = m_madeOnStickGeneration;
    emit carryOnChanged();
    QtConcurrent::run([made = m_madeOnStick] { return infrastructure::engine::findMadeOnTarget(made); })
        .then(this, [this, record](const infrastructure::engine::MadeOnTargetFound &found) {
            m_carryOnLooking = false;
            // Only for the offer it was asked for: a run, another record,
            // the offer gone or another stick since, and it says nothing.
            if (!canCarryOn() || record != m_madeOnStickGeneration || !sameStickAsRead()) {
                emit carryOnChanged();
                return;
            }
            if (!found.refusal.empty()) {
                emit carryOnChanged();
                setErrorMessage(QString::fromStdString(found.refusal));
                return;
            }
            if (found.present.empty()) {
                // The offer goes only once the run has the hold (begin()).
                startCreate(m_rekordboxPath, m_lastSchema, m_lastLabel, {}, {});
                emit carryOnChanged();
                return;
            }
            setErrorMessage({});
            m_carryOnRemoves.clear();
            m_carryOnShown.clear();
            for (const std::string &place : found.present) {
                m_carryOnRemoves.append(pathToQString(pathFromUtf8(place)));
            }
            // The OK hands on the record's own spelling (native on Windows),
            // never one rebuilt from what the page shows.
            m_carryOnShown = found.present;
            emit carryOnChanged();
        });
}

void EngineLibraryCreatorController::confirmCarryOn()
{
    if (!canCarryOn() || m_carryOnRemoves.isEmpty()) {
        return;
    }
    if (!sameStickAsRead()) {
        m_carryOnRemoves.clear();
        m_carryOnShown.clear();
        emit carryOnChanged();
        setErrorMessage(QStringLiteral("This USB Stick is not the one the library was being created on. Put that "
                                       "stick in to carry on."));
        return;
    }
    // Looked at once more in the worker, under the hold, right before
    // anything goes, and only what the page showed may go: what is listed
    // here is only what was there a moment ago. The offer and the list
    // stay until the run has the hold (begin()).
    startCreate(m_rekordboxPath, m_lastSchema, m_lastLabel, m_madeOnStick, m_carryOnShown);
}

void EngineLibraryCreatorController::keepCarryOnForLater()
{
    if (m_carryOnRemoves.isEmpty()) {
        return;
    }
    m_carryOnRemoves.clear();
    m_carryOnShown.clear();
    emit carryOnChanged();
}

void EngineLibraryCreatorController::readStick(const QString &rekordboxPath)
{
    // Another stick now: what waited for the old one to come back is off.
    if (!m_readPath.isEmpty() && !application::samePath(m_readPath.toStdString(), rekordboxPath.toStdString())) {
        m_rerun.cancel();
    }
    m_readPath = rekordboxPath;
    m_strongIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(
        EditSessionRegistry::instance()->mountPointForPath(rekordboxPath));
}

void EngineLibraryCreatorController::create(const QString &rekordboxPath, int schemaGeneration,
                                            const QString &stickLabel)
{
    startCreate(rekordboxPath, schemaGeneration, stickLabel, {}, {});
}

void EngineLibraryCreatorController::startCreate(const QString &rekordboxPath, int schemaGeneration,
                                                 const QString &stickLabel,
                                                 std::vector<infrastructure::engine::MadeOnTarget> removeFirst,
                                                 std::vector<std::string> shown)
{
    if (m_busy) {
        return;
    }
    // A stick the page never read is read now: nothing to compare with.
    if (m_readPath.isEmpty() || !application::samePath(m_readPath.toStdString(), rekordboxPath.toStdString())) {
        readStick(rekordboxPath);
    }
    // A direct write on the stick's library: the new folder joins it.
    m_libraryId = EditSessionRegistry::instance()->libraryIdForPath(rekordboxPath);
    m_rekordboxPath = rekordboxPath;
    m_lastSchema = schemaGeneration;
    m_lastLabel = stickLabel;
    m_writeHold.setActivity(QStringLiteral("engineLibrary"));
    if (auto refusal = m_writeHold.acquire({m_libraryId}, stickLabel, {}, {rekordboxPath}, {m_strongIdAtRead})) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder);
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        return;
    }
    m_rerun.begin(stickLabel.isEmpty()
                      ? QStringLiteral("Creating the Engine library")
                      : QStringLiteral("Creating the Engine library on USB Stick %1").arg(stickLabel),
                  {{EditSessionRegistry::instance()->mountPointForPath(rekordboxPath), rekordboxPath, {}}});
    setErrorMessage({});
    setStatusMessage({});
    setScanProgress(0, 0);
    setWriteSpeed(0.0);
    m_cancel = application::CancellationToken();
    setBusy(true);
    emit cancellableChanged();
    emit carryOnChanged();
    // Awake while the library is written: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Creating an Engine library on a USB stick"));
    // Preferences' copy of rekordbox's analysis, read here on the GUI
    // thread like the syncs read it when they stage (the copy is
    // experimental: off while experimental features are, see
    // SyncAnalysisPolicy; creating the library itself is not).
    application::AnalysisCopyOptions analysis;
    analysis.grids = application::SyncAnalysisPolicy::copyBeatGrids();
    analysis.waveforms = application::SyncAnalysisPolicy::copyWaveforms();
    m_watcher.setFuture(QtConcurrent::run(
        [keepAwake, rekordboxPath, schemaGeneration, analysis, reporter = makeReporter(), cancel = m_cancel,
         run = runForTesting(), removeFirst = std::move(removeFirst), shown = std::move(shown)]() {
            // What a stopped copy left goes first, and only as it left it:
            // anything else there, and nothing is removed and nothing runs.
            // A refusal or a removal cut short leaves the stick written:
            // the record stays, for a Carry on later, never a run by itself.
            if (!removeFirst.empty()) {
                if (const std::string left = infrastructure::engine::removeMadeOnTarget(removeFirst, shown);
                    !left.empty()) {
                    EngineLibraryCreationTaskResult stopped;
                    stopped.errorMessage = QString::fromStdString(left);
                    stopped.stickWritten = true;
                    stopped.madeOnStick = removeFirst;
                    return stopped;
                }
            }
            if (run) {
                return run(rekordboxPath);
            }
            return runEngineLibraryCreation(rekordboxPath, schemaGeneration, analysis, *reporter, cancel);
        }));
}

void EngineLibraryCreatorController::onCreateFinished()
{
    QString thrown;
    EngineLibraryCreationTaskResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_writeHold.release(result.errorMessage.isEmpty() && !result.cancelled);
    // Runs again only when it failed before the copy onto the stick began
    // (then it built in scratch alone), and not when the user stopped it.
    // A throw is taken as before the copy: it says nothing of the stick
    // only when nothing reached it, and the copy reports its own errors.
    // Written, it waits for the stick only to say what the check finds;
    // its "Carry on" comes later.
    m_rerun.end(!result.stickWritten, true, result.cancelled || result.errorMessage.isEmpty());
    // What a written run that failed left on the stick, for its Carry on.
    if (result.stickWritten && !result.errorMessage.isEmpty()) {
        m_madeOnStick = std::move(result.madeOnStick);
    } else {
        m_madeOnStick.clear();
    }
    ++m_madeOnStickGeneration;
    m_carryOnRemoves.clear();
    m_carryOnShown.clear();
    setBusy(false);
    emit cancellableChanged();
    emit carryOnChanged();
    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
    } else if (result.cancelled) {
        setStatusMessage(QStringLiteral("Cancelled, nothing was created."));
    } else {
        const auto count = [](int n, const char *one, const char *many) {
            return QString::number(n) + QLatin1Char(' ') + QLatin1String(n == 1 ? one : many);
        };
        QString said = count(result.tracksCreated, "track", "tracks") + QStringLiteral(" and ")
                       + count(result.cuesCopied, "cue", "cues") + QStringLiteral(" copied");
        if (result.tracksSkipped > 0) {
            said += QStringLiteral("; ") + count(result.tracksSkipped, "track", "tracks")
                    + QStringLiteral(" skipped (no local file)");
        }
        said += QLatin1Char('.');
        if (result.importNotRecorded) {
            // Said here rather than nowhere: the first sign of it would
            // otherwise be a player offering to overwrite this library.
            said += QStringLiteral(" The new library could not record that it came from this rekordbox export, so a "
                                   "Denon player may offer to import the rekordbox library over it. Library Health "
                                   "can mark it imported.");
        }
        const std::string leftOut = infrastructure::engine::describeLeadInShiftDrops(
            result.memoryCuesDroppedByLeadInShift, result.loopsDroppedByLeadInShift);
        if (!leftOut.empty()) {
            said += QStringLiteral(" ") + QString::fromStdString(leftOut) + QStringLiteral(".");
        }
        if (result.tracksWithNamesUnread > 0) {
            said += QLatin1Char(' ') + namesUnreadText(result.tracksWithNamesUnread);
        }
        if (result.tracksWithArtworkUnread > 0) {
            said += QLatin1Char(' ') + artworkUnreadText(result.tracksWithArtworkUnread);
        }
        if (result.tracksWithCuesUnread > 0) {
            said += QLatin1Char(' ') + cuesUnreadText(result.tracksWithCuesUnread);
        }
        if (result.tracksWithCommentUnread > 0) {
            said += QLatin1Char(' ') + commentUnreadText(result.tracksWithCommentUnread);
        }
        for (const QString &part : {result.cuesLeftWithoutRate, result.analysisWarning, result.analysisNote}) {
            if (!part.isEmpty()) {
                said += QLatin1Char(' ') + part;
            }
        }
        setStatusMessage(said);
    }
    // The summary dialog's lines under the counts: the import marker that
    // could not be recorded, and cues the lead-in shift left out.
    const bool created = result.errorMessage.isEmpty() && !result.cancelled;
    QStringList detailLines;
    if (created) {
        if (result.importNotRecorded) {
            detailLines << QStringLiteral("The new library could not record that it came from this rekordbox export, "
                                          "so a Denon player may offer to import the rekordbox library over it. "
                                          "Library Health can mark it imported.");
        }
        const std::string leftOut = infrastructure::engine::describeLeadInShiftDrops(
            result.memoryCuesDroppedByLeadInShift, result.loopsDroppedByLeadInShift);
        if (!leftOut.empty()) {
            detailLines << QString::fromStdString(leftOut) + QStringLiteral(".");
        }
        if (!result.cuesLeftWithoutRate.isEmpty()) {
            detailLines << result.cuesLeftWithoutRate;
        }
        if (result.tracksWithNamesUnread > 0) {
            detailLines << namesUnreadText(result.tracksWithNamesUnread);
        }
        if (result.tracksWithArtworkUnread > 0) {
            detailLines << artworkUnreadText(result.tracksWithArtworkUnread);
        }
        if (result.tracksWithCuesUnread > 0) {
            detailLines << cuesUnreadText(result.tracksWithCuesUnread);
        }
        if (result.tracksWithCommentUnread > 0) {
            detailLines << commentUnreadText(result.tracksWithCommentUnread);
        }
        for (const QString &renamed : result.playlistsRenamed) {
            // Named, not done quietly (#326): Engine cannot hold every name
            // a rekordbox playlist can have, so those get a changed one.
            detailLines << renamed + QStringLiteral(".");
        }
        if (!result.playlistsNotCreated.isEmpty()) {
            // Named, not dropped quietly (#326): a playlist whose folder
            // is missing in the source has no place to go.
            detailLines << QStringLiteral("%1 could not be created in the new library: %2.")
                               .arg(result.playlistsNotCreated.size() == 1 ? QStringLiteral("One playlist")
                                                                            : QStringLiteral("%1 playlists").arg(result.playlistsNotCreated.size()))
                               .arg(result.playlistsNotCreated.join(QStringLiteral(", ")));
        }
        for (const QString &notAdded : result.playlistEntriesNotAdded) {
            // A track in one source playlist more than once (Engine keeps one
            // entry), tracks a playlist refused for another reason, or tracks
            // whose playlist could not be created at all: said, not dropped
            // quietly (#339, #336).
            detailLines << notAdded + QStringLiteral(".");
        }
        if (!result.coversNotReadWhole.isEmpty()) {
            // Left out, not copied in part (#296), and said: the disk the
            // covers are on may be failing.
            // The sentence names five; the log keeps every path.
            std::vector<std::string> covers;
            covers.reserve(static_cast<std::size_t>(result.coversNotReadWhole.size()));
            for (const QString &cover : result.coversNotReadWhole) {
                qWarning("Cover image not read whole, left out: %s", qUtf8Printable(cover));
                covers.push_back(cover.toStdString());
            }
            detailLines << QString::fromStdString(
                seabass::infrastructure::engine::describeCoversNotReadWhole(covers));
        }
        if (!result.analysisWarning.isEmpty()) {
            detailLines << result.analysisWarning;
        }
    }
    const QString leftOutDetail = detailLines.join(QLatin1Char(' '));
    emit writeFinished(QVariantMap{
        // What the user can do now, ahead of the counts (#91).
        {"headline", created ? QStringLiteral("Engine library created.") : QString()},
        {"guidance", created ? QStringLiteral("Denon players can use this stick as it is, no export from %1 "
                                              "needed. After you change cues or playlists in %2, run Sync "
                                              "after %2 Export to carry them over.")
                             .arg(productName(domain::product_names::kEngineDj), productName(domain::product_names::kRekordbox))
                             : QString()},
        {"written", result.cancelled ? 0 : result.tracksCreated},
        {"total", result.tracksTotal},
        {"unit", QStringLiteral("tracks")},
        {"verb", QStringLiteral("created")},
        {"cancelled", result.cancelled},
        {"error", result.errorMessage},
        {"detail", result.cancelled ? QStringLiteral("Stopped at your request. Nothing was created on the stick.")
                                    : leftOutDetail},
        // What the copy of rekordbox's analysis did (Preferences), after
        // everything else, as a sync's save says it.
        {"notes", created ? result.analysisNote : QString()},
    });
}

void EngineLibraryCreatorController::setBusy(bool busy)
{
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    emit busyChanged();
}

void EngineLibraryCreatorController::setScanProgress(int current, int total)
{
    if (m_scanCurrent == current && m_scanTotal == total) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

void EngineLibraryCreatorController::setCurrentPhase(const QString &phase)
{
    if (m_currentPhase == phase) {
        return;
    }
    m_currentPhase = phase;
    emit currentPhaseChanged();
    // A speed is of the phase that measured it.
    setWriteSpeed(0.0);
}

void EngineLibraryCreatorController::setWriteSpeed(double bytesPerSecond)
{
    if (m_writeSpeed == bytesPerSecond) {
        return;
    }
    m_writeSpeed = bytesPerSecond;
    emit writeSpeedChanged();
}

void EngineLibraryCreatorController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void EngineLibraryCreatorController::setStatusMessage(const QString &message)
{
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
