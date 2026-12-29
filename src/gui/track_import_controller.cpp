// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "track_import_controller.hpp"

#include <map>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDate>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>

#include "domain/playlist_choice.hpp"
#include "domain/track_import_plan.hpp"
#include "application/path_key.hpp"
#include "gui/edit/changes/edited_file.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_analysis_change.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/analysis_settings.hpp"
#include "gui/async_request.hpp"
#include "gui/future_result.hpp"
#include "gui/local_file_url.hpp"
#include "gui/product_names.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/track_import_analysis.hpp"
#include "gui/track_import_cover.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"

namespace seabass::gui
{

namespace
{

// How long going away waits for a worker told to stop before letting it
// go, as a page's read waits (AsyncRequest).
constexpr std::chrono::milliseconds LetGoAfter{1000};

// A cue's move as the review shows it, in whole ms with its sign: the move
// as application::cueMoveMs() counts it (the larger of the move and the
// move as stored), cut to whole ms the way the track's largest move is,
// so a row never reads more than its track and never less than the files
// will hold.
int shownMoveMs(double oldMs, double newMs)
{
    const int amount = static_cast<int>(std::floor(application::cueMoveMs(oldMs, newMs)));
    return newMs < oldMs ? -amount : amount;
}

// A track whose audio was damaged, as the result dialogs list it: its
// file's name and what is said of it (damaged_audio.hpp), the same shape
// as a track left out or left alone.
QVariantMap damagedLine(const std::string &file, const DamagedAudio &damaged)
{
    return QVariantMap{{QStringLiteral("name"), pathToQString(pathFromUtf8(file).filename())},
                       {QStringLiteral("why"), QString::fromStdString(damagedAudioWords(damaged))}};
}

// Where the rows' covers are kept: beside the cover cache's file
// (CoverCache::defaultDatabaseFile()), in the platform's cache folder, or
// under SEABASS_HOME when that is set.
QString importCoverRoot()
{
    if (qEnvironmentVariableIsSet("SEABASS_HOME")) {
        return pathToQString(infrastructure::paths::localRoot() / "cache" / "import-covers");
    }
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/seabass/import-covers");
}

// stagedImport's revision: never the same twice in a run, across
// controllers too, so a page handed another controller is never told
// that nothing changed.
int nextStagedImportRevision()
{
    static int revision = 0;
    return ++revision;
}

// A library-keyed map as the page reads it: {library: value}.
QVariantMap idsByLibrary(const std::map<std::string, std::string> &byLibrary)
{
    QVariantMap out;
    for (const auto &[library, value] : byLibrary) {
        out.insert(QString::fromStdString(library), QString::fromStdString(value));
    }
    return out;
}

QVariantMap urlsByLibrary(const std::map<std::string, std::string> &byLibrary)
{
    QVariantMap out;
    for (const auto &[library, path] : byLibrary) {
        out.insert(QString::fromStdString(library), toLocalFileUrl(path));
    }
    return out;
}

}  // namespace

TrackImportController::TrackImportController(QObject *parent)
    : QObject(parent)
    , m_coverFolder(importCoverRoot() + QLatin1Char('/') + QUuid::createUuid().toString(QUuid::WithoutBraces))
{
    connect(&m_watcher, &QFutureWatcher<PreparedImport>::finished, this, &TrackImportController::onPrepared);
    connect(&m_reanalysisWatcher, &QFutureWatcher<PreparedReanalysis>::finished, this,
            &TrackImportController::onReanalysed);
    connect(&m_lookWatcher, &QFutureWatcher<PlaylistImportLook>::finished, this,
            &TrackImportController::onPlaylistsLooked);
    connect(this, &TrackImportController::pendingChanged, this, &TrackImportController::copyChanged);
    // What Import now waits for.
    connect(this, &TrackImportController::busyChanged, this, &TrackImportController::aheadChanged);
    connect(this, &TrackImportController::pendingChanged, this, &TrackImportController::aheadChanged);
    connect(this, &TrackImportController::saveWritingChanged, this, &TrackImportController::aheadChanged);
    // The window's quit guard counts what waits in every queue.
    connect(this, &TrackImportController::queueChanged, this, [this]() {
        EditSessionRegistry::instance()->setQueuedImports(this, static_cast<int>(m_queue.size()));
    });
}

TrackImportController::~TrackImportController()
{
    // The worker is told to stop and waited for a moment, as a page's
    // read is (docs/async-requests.md, rule 7): it stops at its next look
    // at the token, which an analysis takes every piece it reads. One
    // that does not by then (a decoder waiting for a file that stopped
    // answering, a file read from a stick being pulled) is let go rather
    // than freezing the window. It can finish alone: it writes nothing
    // (an offer is read, planned and analysed; only the save writes),
    // and it holds its own copies of the request and the token and
    // reaches this object only through the progress sink's QPointer. Its
    // answer goes nowhere. endProcess() sees to it at the end of the
    // process.
    EditSessionRegistry::instance()->setQueuedImports(this, 0);
    m_cancel.cancel();
    m_lookCancel.cancel();
    if (m_session) {
        m_session->setSaveHandledBy({});
        if (m_session->saveOwed()) {
            m_session->setSaveOwed(false, tr("the import closed before its save ran"));
        }
    }
    if (m_ahead) {
        // A copy ahead goes on its own: its files are taken off, and its
        // lock let go, on a thread, once the save that takes them has
        // ended, or at once when none runs. Never here: the stick may not
        // answer. A flush still running holds the copy too: the lock is
        // let go only after it has ended, so that the copy's files are
        // taken off under it.
        m_ahead->cancel();
        auto end = [ahead = std::move(m_ahead),
                    locks = std::move(m_aheadLocks),
                    flush = m_aheadFlushing ? m_aheadFlush : QFuture<QString>()]() mutable {
            (void)QtConcurrent::run(
                [ahead = std::move(ahead), locks = std::move(locks), flush = std::move(flush)]() mutable {
                    awaitQuietly(flush);
                    ahead.reset();
                    locks.reset();
                });
        };
        if (m_aheadSaving && m_session && m_session->writing()) {
            connect(m_session, &LibraryEditSession::saveFinished, m_session, end, Qt::SingleShotConnection);
        } else {
            end();
        }
    }
    const auto deadline = std::chrono::steady_clock::now()
                          + (AsyncWorkers::instance().shuttingDown() ? std::chrono::milliseconds(0) : LetGoAfter);
    const auto running = [this]() {
        return (m_watcher.future().isValid() && !m_watcher.future().isFinished())
               || (m_reanalysisWatcher.future().isValid() && !m_reanalysisWatcher.future().isFinished())
               || (m_lookWatcher.future().isValid() && !m_lookWatcher.future().isFinished());
    };
    while (running() && std::chrono::steady_clock::now() < deadline) {
        QThread::msleep(5);
    }
    disconnect(&m_watcher, nullptr, this, nullptr);
    disconnect(&m_reanalysisWatcher, nullptr, this, nullptr);
    disconnect(&m_lookWatcher, nullptr, this, nullptr);
    // The rows' covers were for this controller's list alone.
    if (!m_coverFiles.empty()) {
        QDir(m_coverFolder).removeRecursively();
    }
}

void TrackImportController::setExperimentalEnabled(bool enabled)
{
    if (m_experimentalEnabled != enabled) {
        m_experimentalEnabled = enabled;
        emit experimentalEnabledChanged();
        if (!enabled) {
            // Nothing new is staged: what waits for its turn goes.
            clearQueue(tr("Importing tracks was switched off in Preferences."));
        }
    }
}

QVariantList TrackImportController::queue() const
{
    QVariantList list;
    for (const QueuedImport &queued : m_queue) {
        list << QVariantMap{{QStringLiteral("id"), queued.id},
                            {QStringLiteral("name"), queued.name},
                            {QStringLiteral("playlist"), queued.request.playlist
                                                             ? QString::fromStdString(queued.request.playlist->path)
                                                             : QString()}};
    }
    return list;
}

bool TrackImportController::dropQueued(int id)
{
    const auto it =
        std::find_if(m_queue.begin(), m_queue.end(), [id](const QueuedImport &queued) { return queued.id == id; });
    if (it == m_queue.end()) {
        return false;
    }
    m_queue.erase(it);
    if (m_queue.empty() && m_queuePaused) {
        // Nothing left to start again, and nothing still waiting to say.
        m_queuePaused = false;
        if (m_errorMessage == m_queueStopText) {
            setErrorMessage({});
        }
    } else if (m_queuePaused && m_errorMessage == m_queueStopText) {
        // Said again without the one taken out.
        stopQueue(m_queueStopWhy);
        return true;
    }
    emit queueChanged();
    return true;
}

void TrackImportController::resumeQueue()
{
    if (!m_queuePaused) {
        return;
    }
    m_queuePaused = false;
    setErrorMessage({});
    emit queueChanged();
    pumpSoon();
}

void TrackImportController::clearQueue(const QString &why, const QString &next)
{
    if (m_queue.empty() && !m_queuePaused) {
        return;
    }
    QStringList names;
    for (const QueuedImport &queued : m_queue) {
        names << queued.name;
    }
    m_queue.clear();
    m_queuePaused = false;
    if (!names.isEmpty()) {
        // Kept for the head running meanwhile (onPrepared()): a second
        // clear during it adds its names, the latest reason said.
        if (!m_clearedSinceHead) {
            m_clearedSinceHead = ClearedQueue{why, next, {}};
        }
        m_clearedSinceHead->why = why;
        m_clearedSinceHead->next = next;
        for (const QString &name : names) {
            if (!m_clearedSinceHead->names.contains(name)) {
                m_clearedSinceHead->names << name;
            }
        }
        sayNotImported(why, names, next);
    }
    emit queueChanged();
}

void TrackImportController::sayNotImported(const QString &why, const QStringList &names, const QString &next)
{
    // Nothing that waited goes without a word, not even during a quiet
    // staging (stagePrepared()).
    const bool keepUnsaid = std::exchange(m_keepUnsaid, false);
    setErrorSource(QStringLiteral("import"));
    setErrorMessage(tr("%1 These were waiting their turn and are not imported: %2. %3")
                        .arg(why, names.join(QStringLiteral(", ")),
                             next.isEmpty() ? tr("Offer them again to import them.") : next));
    m_keepUnsaid = keepUnsaid;
}

void TrackImportController::resultClosed()
{
    // Closed without taking the possible duplicates in: the tracks copied
    // ahead are saved now.
    saveAwaited();
    if (m_resultOpen) {
        m_resultOpen = false;
        emit queueChanged();
        pumpSoon();
    }
}

bool TrackImportController::importWhatFits()
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    if (!m_noRoomRequest) {
        return false;
    }
    if (!allowedToStage()) {
        // Said why; nothing of the offer is imported, and the queue goes
        // on as after Import nothing.
        importNothing();
        return false;
    }
    ImportRequest again = *std::exchange(m_noRoomRequest, std::nullopt);
    again.importWhatFits = true;
    m_noRoom.clear();
    emit noRoomChanged();
    // Prepared again as it was asked (a batch that waits is joined as it
    // would have been), the files that do not fit left out. The queue
    // waits for its result.
    const bool started = start(std::move(again), true);
    if (m_resultOpen) {
        m_resultOpen = false;
        emit queueChanged();
        pumpSoon();
    }
    return started;
}

void TrackImportController::importNothing()
{
    // Nothing of the offer was staged or copied: there is nothing to take
    // back, and a batch that waited still waits as it was.
    m_noRoomRequest.reset();
    if (!m_noRoom.isEmpty()) {
        m_noRoom.clear();
        emit noRoomChanged();
    }
    resultClosed();
}

void TrackImportController::stopQueue(const QString &why)
{
    if (m_queue.empty()) {
        if (m_runningFromQueue && m_busy) {
            // The head may yet go back into the queue (onPrepared()): it
            // stops there then.
            m_queueStopWhy = why;
            m_stopOnRequeue = true;
        }
        return;
    }
    m_queuePaused = true;
    m_queueStopWhy = why;
    QStringList names;
    for (const QueuedImport &queued : m_queue) {
        names << queued.name;
    }
    setErrorSource(QStringLiteral("import"));
    m_queueStopText = tr("%1 Still waiting: %2. Press Start again in the import panel, or take any of them out "
                         "with Don't import.")
                          .arg(why, names.join(QStringLiteral(", ")));
    setErrorMessage(m_queueStopText);
    emit queueChanged();
}

void TrackImportController::pumpSoon()
{
    // From the event loop: a save that has just finished may still be
    // writing() while it tells so.
    QTimer::singleShot(0, this, &TrackImportController::pumpQueue);
}

void TrackImportController::pumpQueue()
{
    // A quit waiting for its save (the window's quit summary) starts
    // nothing new: the next offer would stage behind that summary. Nor
    // does a window on its way out: the quit summary clears its flag just
    // before it quits.
    auto *registry = EditSessionRegistry::instance();
    // Nor while a copy ahead holds the stick: one writer at a time.
    if (m_queue.empty() || m_queuePaused || m_resultOpen || m_busy || m_ahead || m_aheadEnding > 0 || !m_session
        || m_session->writing() || m_session->pendingCount() > 0 || registry->quitAfterSave() || registry->quitting()) {
        return;
    }
    if (!m_experimentalEnabled) {
        clearQueue(tr("Importing tracks was switched off in Preferences."));
        return;
    }
    QueuedImport next = std::move(m_queue.front());
    m_queue.pop_front();
    emit queueChanged();
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    m_runningFromQueue = next;
    m_clearedSinceHead.reset();
    if (!start(next.request, false, next.joinsFirst, true)) {
        m_runningFromQueue.reset();
        stopQueue(tr("\"%1\" could not be started, so the queue stopped: %2").arg(next.name, m_errorMessage));
    }
}

bool TrackImportController::shouldQueue(const ImportRequest &request) const
{
    if (m_reanalysisRunning) {
        return false;  // refused as it is: an import waits for no analysis
    }
    auto *registry = EditSessionRegistry::instance();
    const LibraryEditSession *session = registry->sessionFor(
        registry->libraryIdForPath(request.rekordboxPath.isEmpty() ? request.enginePath : request.rekordboxPath));
    // Another stick's offer is no turn of this one's. No session at all
    // (none attached yet, hard to reach while something runs) queues
    // nothing either: start() then attaches it or says why it cannot.
    if (!session || session != m_session) {
        return false;
    }
    // An open result with nothing staged is replaced by no offer. One
    // whose batch waits for Save is left to start(): an offer into the
    // same playlist joins that batch (its joined result is told in its
    // place), one into another playlist is refused.
    return m_busy || m_ahead || m_aheadEnding > 0 || (m_resultOpen && session->pendingCount() == 0)
        || session->writing() || !m_queue.empty();
}

QString TrackImportController::waitingRefusal(bool forPlaylists) const
{
    if (!m_reanalysed.empty()) {
        return tr("Tracks analysed again are waiting to be saved: an import is checked against the stick as it is. "
                  "Save or take them back first.");
    }
    if (forPlaylists && !m_staged.empty()) {
        return tr("Tracks are waiting to be saved. Save them, or press Discard import, then import the folder with "
                  "its playlists.");
    }
    return tr("Save or discard the edits that are waiting first: an import is checked against the stick as it is now.");
}

bool TrackImportController::allowedToStage()
{
    if (!m_experimentalEnabled) {
        setErrorMessage(tr("Importing tracks and Analyse again are experimental features, switched off in "
                                       "Preferences."));
        return false;
    }
    return true;
}

ImportAnalyser TrackImportController::analyser() const
{
    if (m_analyserForTesting) {
        return m_analyserForTesting;
    }
    // The tempo range as Preferences has it now: it may have changed
    // since the last run.
    const QSettings settings = openSeabassSettings();
    const domain::GridOptions options = storedAnalysisGridOptions(settings);
    return [options](const std::string &file, const application::CancellationToken &cancel, std::string *whyNot) {
        return analyseForImport(file, cancel, options, whyNot);
    };
}

void TrackImportController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
}

void TrackImportController::setProgress(const QString &step, int done, int total, const QString &file,
                                        const QStringList &inHand, double fraction, bool planned)
{
    if (m_progressStep != step || m_progressDone != done || m_progressTotal != total || m_progressFile != file
        || m_progressFiles != inHand || m_progressFraction != fraction || m_progressPlanned != planned) {
        m_progressFiles = inHand;
        m_progressFraction = fraction;
        m_progressPlanned = planned;
        m_progressStep = step;
        m_progressDone = done;
        m_progressTotal = total;
        m_progressFile = file;
        emit progressChanged();
    }
}

void TrackImportController::cancel()
{
    cancelPlaylistLook();
    if (m_busy) {
        m_saveMetRead = false;  // nothing to say of a run the person stopped
        m_cancel.cancel();
        // Its files go too (finishAhead()).
        if (m_ahead) {
            m_ahead->cancel();
        }
        emit aheadChanged();
    } else if (m_aheadFlushing) {
        // Prepared, not yet saved: taken off rather than saved. The copy
        // stops at once, and the flush does not start; the progress shows
        // until they are off.
        m_aheadCancelled = true;
        if (m_ahead) {
            m_ahead->cancel();
        }
        emit aheadChanged();
    }
}

void TrackImportController::setErrorMessage(const QString &message)
{
    if (m_keepUnsaid && !message.isEmpty()) {
        return;
    }
    if (m_errorMessage != message || (!message.isEmpty() && m_shownErrorSource != m_errorSource)) {
        m_errorMessage = message;
        m_shownErrorSource = m_errorSource;
        emit errorMessageChanged();
    }
}

void TrackImportController::refreshStagedImport()
{
    // The rows as the save will write them: the batch's changes in the
    // session's order, which is the save's.
    QVariantList rows;
    int atIndex = -1;
    if (m_session && !m_staged.empty()) {
        std::map<std::string, std::shared_ptr<ImportTrackChange>> imports;
        std::vector<std::shared_ptr<ImportTrackChange>> inOrder;
        for (const auto &change : m_session->pendingChanges()) {
            if (m_staged.count(change->id()) == 0) {
                continue;
            }
            if (auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                imports[import->destinationFile()] = import;
                inOrder.push_back(import);
            }
        }
        const auto rowOf = [this](const ImportTrackChange &import) {
            const domain::ImportedTrack &track = import.track();
            const auto cover = m_covers.find(import.id());
            return QVariantMap{
                {QStringLiteral("changeId"), import.id()},
                {QStringLiteral("existing"), false},
                {QStringLiteral("filePath"), QString::fromStdString(import.destinationFile())},
                // The file on the computer it is copied from: what waits
                // is not offered again (Browse's "Add to the library").
                {QStringLiteral("sourceFile"), QString::fromStdString(import.sourceFile())},
                {QStringLiteral("title"), QString::fromStdString(track.title)},
                {QStringLiteral("artist"), QString::fromStdString(track.artist)},
                {QStringLiteral("album"), QString::fromStdString(track.album)},
                {QStringLiteral("genre"), QString::fromStdString(track.genre)},
                {QStringLiteral("durationSeconds"), track.durationSeconds},
                {QStringLiteral("bpm"), track.bpm},
                {QStringLiteral("key"), QString::fromStdString(track.key)},
                {QStringLiteral("bitrate"), track.bitrate},
                {QStringLiteral("artworkPath"), cover == m_covers.end() ? QString() : cover->second},
            };
        };
        // One row a track (#461), however many playlists of the batch it
        // goes into: each row names them (playlists) with the changes that
        // put it there (changeIds), in the save's order.
        std::map<std::string, qsizetype> rowOfFile;
        std::set<std::string> rowed;
        for (const auto &change : m_session->pendingChanges()) {
            if (m_staged.count(change->id()) == 0) {
                continue;
            }
            if (const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
                const QString playlist = QString::fromStdString(entry->playlist());
                const std::string key = application::normalizedPathKey(entry->filePath());
                if (const auto known = rowOfFile.find(key); known != rowOfFile.end()) {
                    QVariantMap row = rows[known->second].toMap();
                    row.insert(QStringLiteral("playlists"), row.value(QStringLiteral("playlists")).toStringList() << playlist);
                    row.insert(QStringLiteral("changeIds"), row.value(QStringLiteral("changeIds")).toStringList() << entry->id());
                    rows[known->second] = row;
                    continue;
                }
                const auto import = imports.find(entry->filePath());
                QVariantMap row = import != imports.end()
                                      ? rowOf(*import->second)
                                      : QVariantMap{{QStringLiteral("changeId"), entry->id()},
                                                    {QStringLiteral("existing"), true},
                                                    {QStringLiteral("filePath"), QString::fromStdString(entry->filePath())},
                                                    {QStringLiteral("title"), entry->subject()}};
                if (import != imports.end()) {
                    rowed.insert(import->first);
                }
                row.insert(QStringLiteral("playlists"), QStringList{playlist});
                row.insert(QStringLiteral("changeIds"), QStringList{entry->id()});
                rowOfFile.emplace(key, rows.size());
                rows << row;
            } else if (const auto place = std::dynamic_pointer_cast<PlaceInPlaylistChange>(change)) {
                atIndex = place->toIndex();
            }
        }
        // The new tracks in no playlist of the batch: a row each too, in
        // the save's order.
        for (const auto &import : inOrder) {
            if (rowed.count(import->destinationFile()) == 0) {
                QVariantMap row = rowOf(*import);
                row.insert(QStringLiteral("playlists"), QStringList{});
                row.insert(QStringLiteral("changeIds"), QStringList{});
                rows << row;
            }
        }
    }
    m_stagedImport = QVariantMap{
        {QStringLiteral("revision"), nextStagedImportRevision()},
        {QStringLiteral("playlist"), stagedPlaylist()},
        {QStringLiteral("isNew"), stagedPlaylistIsNew()},
        {QStringLiteral("atIndex"), atIndex},
        {QStringLiteral("rows"), rows},
        {QStringLiteral("landed"), m_landed},
    };
    pruneCovers();
    emit stagedImportChanged();
}

QString TrackImportController::keepCover(const std::string &jpeg)
{
    const QByteArray bytes = QByteArray::fromStdString(jpeg);
    const QString file = m_coverFolder + QLatin1Char('/')
                         + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex())
                         + QStringLiteral(".jpg");
    if (m_coverFiles.count(file) > 0) {
        return file;
    }
    QDir().mkpath(m_coverFolder);
    QFile out(file);
    if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.flush()) {
        out.close();
        QFile::remove(file);
        // The row shows the track without a cover; the save reads it from
        // the file all the same.
        return {};
    }
    m_coverFiles.insert(file);
    return file;
}

void TrackImportController::pruneCovers()
{
    // A cover is kept while a row shows it: a staged track's, or one the
    // last save wrote until the stick has been read again.
    std::set<QString> shown;
    for (const QVariant &row : m_landed) {
        shown.insert(row.toMap().value(QStringLiteral("changeId")).toString());
    }
    std::erase_if(m_covers, [&](const auto &entry) {
        return m_staged.count(entry.first) == 0 && shown.count(entry.first) == 0;
    });
    std::set<QString> used;
    for (const auto &[id, file] : m_covers) {
        used.insert(file);
    }
    std::erase_if(m_coverFiles, [&](const QString &file) {
        if (used.count(file) > 0) {
            return false;
        }
        QFile::remove(file);
        return true;
    });
}

void TrackImportController::releaseLanded()
{
    if (m_landed.isEmpty()) {
        return;
    }
    m_landed.clear();
    refreshStagedImport();
}

void TrackImportController::pruneCueReview()
{
    const std::size_t before = m_reviewed.size();
    std::erase_if(m_reviewed, [this](const auto &change) { return m_reanalysed.count(change->id()) == 0; });
    if (m_reviewed.size() != before) {
        emit cueReviewChanged();
    }
}

void TrackImportController::forgetReanalysis()
{
    if (!m_reviewed.empty()) {
        m_reviewed.clear();
        emit cueReviewChanged();
    }
    if (m_reanalysed.empty()) {
        return;
    }
    m_reanalysed.clear();
    ++m_pendingRevision;
    emit pendingChanged();
}

void TrackImportController::forgetStaged()
{
    // Taken back or discarded while its possible duplicates waited for an
    // answer: the tracks copied ahead go.
    if (std::exchange(m_aheadAwaiting, false)) {
        dropAhead();
    }
    if (m_staged.empty() && m_stagedTracks == 0) {
        return;
    }
    m_staged.clear();
    m_stagedImports.clear();
    m_stagedTracks = 0;
    m_stagedExisting = 0;
    ++m_pendingRevision;
    refreshStagedImport();
    emit pendingChanged();
}

bool TrackImportController::attachSession(const QString &rekordboxPath, const QString &enginePath)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session =
        registry->sessionFor(registry->libraryIdForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath));
    if (session != m_session) {
        // A look was of the stick that went.
        cancelPlaylistLook();
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
            if (m_session->saveOwed()) {
                m_session->setSaveOwed(false, tr("the import moved on to another stick before its save ran"));
            }
        }
        const bool landed = !m_landed.isEmpty();
        m_landed.clear();
        forgetStaged();
        forgetReanalysis();
        if (landed) {
            refreshStagedImport();
        }
        m_session = session;
        syncSaveImportMark();
        m_aheadSaveOwed = false;
        m_saveMetAheadEnding = false;
        // The queue was of the stick that went, and so was the result it
        // waited for.
        m_resultOpen = false;
        clearQueue(tr("The import panel moved on to another stick."));
        emit saveWritingChanged();
        emit copyChanged();
        if (m_session) {
            connect(m_session, &LibraryEditSession::writeProgressChanged, this, &TrackImportController::copyChanged);
            connect(m_session, &LibraryEditSession::stateChanged, this, &TrackImportController::copyChanged);
            connect(m_session, &LibraryEditSession::pendingChanged, this, &TrackImportController::copyChanged);
            connect(m_session, &LibraryEditSession::stickPresenceChanged, this, &TrackImportController::copyChanged);
            // A pulled stick takes its queue along: nothing of it could
            // be read or written.
            connect(m_session, &LibraryEditSession::stickPresenceChanged, this, [this]() {
                if (m_session && !m_session->stickPresent()) {
                    // The tracks copied ahead that waited for the answer
                    // about possible duplicates cannot be saved now.
                    if (m_aheadAwaiting) {
                        dropAhead(aheadGoneWhileAwaiting());
                    }
                    clearQueue(tr("%1 was removed.").arg(m_session->stickName()),
                               tr("Plug %1 back in, then offer them again to import them.")
                                   .arg(m_session->stickName()));
                }
            });
            connect(m_session, &LibraryEditSession::stateChanged, this, &TrackImportController::saveWritingChanged);
            connect(m_session, &LibraryEditSession::stateChanged, this, &TrackImportController::syncSaveImportMark);
            // Stopped at once rather than after an analysis that would not
            // be used. During the analysis the stick has been read.
            connect(m_session, &LibraryEditSession::stateChanged, this, [this]() {
                if (m_busy && !m_cancel.cancelled() && m_session && m_session->writing()
                    && m_progressStep != QLatin1String("analysis")) {
                    m_saveMetRead = true;
                    m_cancel.cancel();
                }
            });
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                if (m_reanalysed.erase(changeId) > 0) {
                    ++m_pendingRevision;
                    emit pendingChanged();
                    pruneCueReview();
                }
                if (const auto made = m_foundCreates.find(changeId); made != m_foundCreates.end()) {
                    // A playlist of the folder that landed, by a save
                    // cancelled after it (#461): what still waits is added
                    // to it where it lacks a track, not refused as a clash.
                    for (ImportPlaylist &list : m_request.foundPlaylists) {
                        if (list.path == made->second) {
                            list.create = false;
                            list.mustBeNew = false;
                            list.createWhereMissing = true;
                        }
                    }
                    m_foundCreates.erase(made);
                }
                if (m_staged.count(changeId) > 0) {
                    // Its row is written: shown as it was until the page
                    // has read the stick again.
                    for (const QVariant &row : m_stagedImport.value(QStringLiteral("rows")).toList()) {
                        if (row.toMap().value(QStringLiteral("changeId")).toString() == changeId) {
                            m_landed << row;
                        }
                    }
                }
                if (m_staged.erase(changeId) > 0) {
                    // Every change of the batch is something the page
                    // has to read again.
                    ++m_appliedTracks;
                    if (m_stagedImports.erase(changeId) > 0) {
                        --m_stagedTracks;
                    }
                    if (m_staged.empty()) {
                        m_stagedExisting = 0;
                    }
                    // The rows are read again at the end of the save
                    // (saveFinished): every change it applied has its
                    // row in `landed` by then.
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
            });
            // Free Up Space's Save, taken here, was taken back (#650): the
            // import goes on as if it had not been pressed.
            connect(m_session, &LibraryEditSession::owedSaveTakenBack, this, [this]() {
                if (m_session && !m_session->saveOwed()) {
                    m_aheadSaveAsked = false;
                    m_aheadAnsweringPress = false;
                    m_aheadSaveOwed = false;
                    emit aheadChanged();
                }
            });
            connect(m_session, &LibraryEditSession::aboutToSave, this, [this]() {
                m_saveMetAheadEnding = m_aheadEnding > 0;
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
                if (std::exchange(m_aheadSaving, false)) {
                    // The files copied ahead the save did not take are
                    // taken off, and the lock it was handed let go.
                    const bool failed = summary.value("cancelled").toBool()
                        || !summary.value("error").toString().isEmpty() || summary.value("rolledBack").toBool();
                    const bool freeUpOnly = std::exchange(m_aheadForFreeUpOnly, false);
                    dropAhead(failed ? tr("The save did not finish, so the tracks "
                                          "copied ahead to %1 were taken off "
                                          "again. What still waits is copied when "
                                          "you press Save.")
                                           .arg(m_session ? m_session->stickName() : QString())
                              : freeUpOnly ? freeUpSavedWhileAwaiting()
                                           : QString());
                }
                // A Save owed since a copy was taken off, while this save
                // wrote: run now, unless this one was cancelled, went back
                // or failed, whose words say what to do, or nothing waits.
                // A save pressed while the copy was taken off that found the
                // stick held by that copy did not fail: the Save owed still
                // runs. Refused for another reason, it failed.
                const bool metAheadEnding = std::exchange(m_saveMetAheadEnding, false);
                if (m_aheadSaveOwed) {
                    const bool failed = !summary.value("error").toString().isEmpty()
                                        && !(metAheadEnding && summary.value("stickBusy").toBool());
                    if (summary.value("cancelled").toBool() || summary.value("rolledBack").toBool() || failed
                        || !m_session || m_session->pendingCount() == 0) {
                        m_aheadSaveOwed = false;
                    } else {
                        // Still to run: whoever waits for this Save's end
                        // waits on.
                        m_session->setSaveOwed(true);
                        QMetaObject::invokeMethod(this, &TrackImportController::runOwedSave, Qt::QueuedConnection);
                    }
                }
                if (m_appliedTracks > 0) {
                    refreshStagedImport();
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
                const bool wrote = m_appliedTracks > 0 && summary.value("written").toInt() > 0;
                m_appliedTracks = 0;
                if (wrote) {
                    emit tracksImported();
                }
                // The next offer waits for a copy that did not finish: the
                // stick is not as the person expects it to be.
                if (summary.value("cancelled").toBool()) {
                    stopQueue(tr("The copy was cancelled, so the queue stopped."));
                } else if (!summary.value("error").toString().isEmpty() || summary.value("rolledBack").toBool()) {
                    stopQueue(tr("The copy did not finish, so the queue stopped."));
                }
                pumpSoon();
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                // Nothing is left for a Save owed to save.
                m_aheadSaveOwed = false;
                if (m_session && m_session->saveOwed()) {
                    m_session->setSaveOwed(false, tr("its changes were discarded before it ran"));
                }
                const bool landed = !m_landed.isEmpty();
                m_landed.clear();
                forgetStaged();
                forgetReanalysis();
                if (landed) {
                    refreshStagedImport();
                    emit pendingChanged();
                }
                pumpSoon();
            });
            // A change of the batch taken back elsewhere (the session's
            // own list): what is left of it is no longer what was
            // rehearsed, so the count follows the session.
            connect(m_session, &LibraryEditSession::pendingChanged, this, [this]() {
                if (!m_session || m_session->writing()) {
                    return;
                }
                if (m_session->pendingCount() == 0) {
                    pumpSoon();  // taken back elsewhere: the next offer's turn
                }
                // A new analysis taken back elsewhere is no longer waiting.
                const QStringList ids = m_session->pendingIds();
                const std::set<QString> pending(ids.begin(), ids.end());
                const std::size_t reanalysed = m_reanalysed.size();
                std::erase_if(m_reanalysed, [&](const auto &entry) { return pending.count(entry.first) == 0; });
                if (m_reanalysed.size() != reanalysed) {
                    ++m_pendingRevision;
                    emit pendingChanged();
                    pruneCueReview();
                }
                if (m_staged.empty()) {
                    return;
                }
                int tracks = 0;
                std::set<QString> still;
                for (const QString &id : m_staged) {
                    if (pending.count(id) > 0) {
                        still.insert(id);
                        tracks += m_stagedImports.count(id) > 0 ? 1 : 0;
                    }
                }
                if (still.size() != m_staged.size()) {
                    int existing = 0;
                    for (const QString &id : still) {
                        existing += m_stagedExistingIds.count(id) > 0 ? 1 : 0;
                    }
                    m_stagedExisting = existing;
                    m_staged = std::move(still);
                    m_stagedTracks = tracks;
                    ++m_pendingRevision;
                    refreshStagedImport();
                    emit pendingChanged();
                }
            });
        }
    }
    if (!m_session) {
        setErrorMessage(tr("This stick has no edit session open."));
        return false;
    }
    m_session->setLibraryPaths(rekordboxPath, enginePath);
    if (m_session->writing()) {
        // Which save, and what to do: a background copy is one the page
        // shows in its panel and may be cancelled there.
        setErrorMessage(m_session->writeRefusalText());
        return false;
    }
    return true;
}

bool TrackImportController::importFiles(const QString &rekordboxPath, const QString &enginePath,
                                        const QVariantList &files, const QString &listed, bool create, int atIndex,
                                        const QStringList &titles)
{
    // Browse may list it by its path and its place, beside another of that
    // path (domain::PlaylistNames).
    std::vector<std::string> itsTitles;
    for (const QString &title : titles) {
        itsTitles.push_back(title.toStdString());
    }
    const QString playlist =
        create ? listed : QString::fromStdString(domain::playlistPathListedAs(listed.toStdString(), itsTitles));
    ImportRequest request;
    if (!requestFor(files, request)) {
        return false;
    }
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    if (!playlist.isEmpty()) {
        ImportPlaylist into;
        into.path = playlist.toStdString();
        into.create = create;
        if (create) {
            if (playlist.contains(QLatin1Char(';'))) {
                setErrorMessage(tr("A playlist name cannot hold \";\": %1 uses that character to tell a name from its "
                                   "folder. Choose another name.")
                                    .arg(productName(domain::product_names::kEngineDj)));
                return false;
            }
            // Made at the top level: a "/" in the name is part of its one
            // title (#324).
            into.titles = {into.path};
        }
        if (atIndex >= 0) {
            into.atIndex = atIndex;
        }
        if (!create && !titles.isEmpty() && titles.join(QLatin1Char('/')) == playlist) {
            into.wanted = domain::PlaylistPath::of(itsTitles);
        }
        request.playlist = into;
    }
    return start(std::move(request));
}

bool TrackImportController::importMakingPlaylistWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                             const QVariantList &files, const QString &playlist,
                                                             int atIndex)
{
    ImportRequest request;
    if (!requestFor(files, request)) {
        return false;
    }
    if (playlist.isEmpty() || playlist.contains(QLatin1Char('/'))) {
        setErrorMessage(tr("The playlist is made at the top level; \"%1\" is no name for it.").arg(playlist));
        return false;
    }
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    ImportPlaylist into;
    into.path = playlist.toStdString();
    into.createWhereMissing = true;
    if (atIndex >= 0) {
        into.atIndex = atIndex;
    }
    request.playlist = into;
    return start(std::move(request), false, true);
}

bool TrackImportController::requestFor(const QVariantList &files, ImportRequest &request)
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    if (!allowedToStage()) {
        return false;
    }
    for (const QVariant &file : files) {
        // A drop hands over URLs, a caller plain paths. A plain Windows
        // path read as a URL has its drive letter for a scheme ("C:/x" is
        // scheme "c"), so text is a path unless it is a file: URL or has a
        // scheme of more than one letter (#208).
        const bool isUrl = file.metaType() == QMetaType::fromType<QUrl>();
        const QString text = file.toString();
        const QUrl url = isUrl ? file.toUrl() : QUrl(text);
        QString path;
        if (url.isLocalFile()) {
            path = url.toLocalFile();
        } else if (!isUrl && url.scheme().size() <= 1) {
            path = text;
        }
        if (!path.isEmpty()) {
            request.offered.push_back(QFileInfo(path).absoluteFilePath().toStdString());
        }
    }
    if (request.offered.empty()) {
        setErrorMessage(tr("Nothing that was dropped is a file on this computer."));
        return false;
    }
    return true;
}

bool TrackImportController::lookForPlaylists(const QString &rekordboxPath, const QString &enginePath,
                                             const QVariantList &files)
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    ImportRequest request;
    if (!requestFor(files, request)) {
        return false;
    }
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    // Not while this import writes or prepares: the playlists it reads
    // may be half written (the look takes the stick's lock as well, for
    // any other writer).
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *writer = registry->sessionFor(stickIdOf(any));
    if (m_busy || m_ahead || m_aheadFlushing || (writer && writer->writing())) {
        setErrorMessage(
            tr("A save or an import is writing to the stick now. Drop the folder again once it has finished."));
        return false;
    }
    // Edits waiting: said before anything is asked, as the import would
    // say it after every question was answered (#461 S9).
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (m_session->pendingCount() > 0) {
        setErrorMessage(waitingRefusal(true));
        return false;
    }
    if (m_lookingForPlaylists) {
        // The look in hand stops; this one starts once it has.
        m_lookCancel.cancel();
        m_lookQueued = std::move(request);
        m_playlistImport.clear();
        return true;
    }
    startPlaylistLook(std::move(request));
    return true;
}

QString TrackImportController::stickIdOf(const QString &libraryPath) const
{
    return m_stickIdForTesting ? m_stickIdForTesting(libraryPath)
                               : EditSessionRegistry::instance()->libraryIdForPath(libraryPath);
}

void TrackImportController::startPlaylistLook(ImportRequest request)
{
    m_playlistImport.clear();
    m_lookCancel = application::CancellationToken();
    m_lookStick = stickIdOf(request.rekordboxPath.isEmpty() ? request.enginePath : request.rekordboxPath);
    if (!m_lookingForPlaylists) {
        m_lookingForPlaylists = true;
        emit lookingForPlaylistsChanged();
    }
    // A read, as an offer's is (runRead()): it holds its own copies of the
    // request and the token.
    m_lookWatcher.setFuture(
        runRead([request, cancel = m_lookCancel, hook = m_lookHookForTesting]() {
            if (hook) {
                hook(cancel);
            }
            return gui::lookForPlaylists(request, cancel);
        }));
}

void TrackImportController::cancelPlaylistLook()
{
    m_lookCancel.cancel();
    m_lookQueued.reset();
    m_playlistImport.clear();
}

void TrackImportController::onPlaylistsLooked()
{
    QString thrown;
    PlaylistImportLook look = takeResult(m_lookWatcher, &thrown);
    if (m_lookQueued) {
        // Superseded by a drop that came while it ran.
        ImportRequest next = std::move(*m_lookQueued);
        m_lookQueued.reset();
        startPlaylistLook(std::move(next));
        return;
    }
    m_lookingForPlaylists = false;
    const QString any = look.request.rekordboxPath.isEmpty() ? look.request.enginePath : look.request.rekordboxPath;
    if (m_lookCancel.cancelled()) {
        m_playlistImport.clear();
    } else if (!thrown.isEmpty()) {
        m_playlistImport.setLook(std::nullopt, thrown);
    } else if (stickIdOf(any) != m_lookStick) {
        // An id is empty only for a look without a library path; empty on
        // both sides is the same (no) stick, not a change.
        m_playlistImport.setLook(std::nullopt, tr("The stick changed while its playlists were looked at. Drop the "
                                                  "folder again."));
    } else {
        m_lookRequest = look.request;
        m_playlistImport.setLook(std::move(look.section), QString::fromStdString(look.refusal));
    }
    emit lookingForPlaylistsChanged();
    emit playlistLookFinished();
}

bool TrackImportController::importWithPlaylists()
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    const std::optional<PlaylistImportSection> &section = m_playlistImport.section();
    if (!section || m_lookingForPlaylists) {
        setErrorMessage(tr("There are no playlists looked at to import. Drop the folder again."));
        return false;
    }
    if (!section->ready()) {
        setErrorMessage(tr("Choose what happens to each playlist that is on the stick already, then import."));
        return false;
    }
    const QString any = m_lookRequest.rekordboxPath.isEmpty() ? m_lookRequest.enginePath : m_lookRequest.rekordboxPath;
    if (stickIdOf(any) != m_lookStick) {
        setErrorMessage(tr("The stick changed since its playlists were looked at. Drop the folder again."));
        return false;
    }
    if (!allowedToStage()) {
        return false;
    }
    ImportRequest request = importRequestWithPlaylists(m_lookRequest, *section);
    if (!start(std::move(request))) {
        return false;
    }
    m_playlistImport.clear();
    return true;
}

bool TrackImportController::importPossibleDuplicates()
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    if (m_possibleDuplicates.empty() || m_request.offered.empty() || !allowedToStage()) {
        return false;
    }
    // Taken in while the tracks copied ahead are still written out (the
    // result opens before that ends): prepared again once it has ended,
    // so that the copy is not flushed twice at once (finishAhead()).
    if (m_ahead && m_aheadFlushing) {
        m_aheadLater = AheadLater::TakeIn;
        return true;
    }
    // Prepared again, a track copied ahead may get another destination (a
    // folder now split): copied once more there, a wasted copy, nothing lost.
    ImportRequest again = m_request;
    again.importAnyway.insert(m_possibleDuplicates.begin(), m_possibleDuplicates.end());
    // The batch staged from the offer waits until the new one is ready,
    // as a batch that is joined does (onPrepared()): a start refused or
    // cancelled leaves it as it was.
    const bool awaiting = std::exchange(m_aheadAwaiting, false);
    if (!start(std::move(again), true)) {
        m_aheadAwaiting = awaiting;
        return false;
    }
    // The tracks copied ahead are saved with the possible duplicates, in
    // one save, once the offer is prepared again (finishAhead()).
    if (awaiting) {
        m_keep = true;
        emit aheadChanged();
    }
    return true;
}

bool TrackImportController::start(ImportRequest request, bool replacesStaged, bool joinsFirst, bool fromQueue)
{
    if (!replacesStaged && !fromQueue && shouldQueue(request)) {
        QueuedImport queued;
        const QString first = QFileInfo(QString::fromStdString(request.offered.front())).fileName();
        const int count = static_cast<int>(request.offered.size());
        // While a copy ahead imports the tracks in hand, files offered
        // meanwhile are more of them. A folder keeps its name: how many
        // tracks it holds is not known before it is read.
        const bool filesOnly =
            std::none_of(request.offered.begin(), request.offered.end(), [](const std::string &offered) {
                return QFileInfo(QString::fromStdString(offered)).isDir();
            });
        queued.name = m_keep && filesOnly
            ? (count == 1 ? tr("Import 1 more track") : tr("Import %n more tracks", "", count))
            : count > 1 ? tr("%1 and %2 more").arg(first).arg(count - 1)
                        : first;
        queued.request = std::move(request);
        queued.joinsFirst = joinsFirst;
        queued.id = m_nextQueueId++;
        m_queue.push_back(std::move(queued));
        emit queueChanged();
        pumpSoon();
        return true;
    }
    if (m_busy) {
        setErrorMessage(m_reanalysisRunning
                            ? tr("Tracks are being analysed again. Import when that has finished.")
                            : tr("An import is being prepared already."));
        return false;
    }
    if (!attachSession(request.rekordboxPath, request.enginePath)) {
        return false;
    }
    bool joins = false;
    if (m_session->pendingCount() > 0) {
        // More for the playlist of the batch that waits: the two offers
        // become one, prepared again from the start, so that what is
        // staged is still one batch rehearsed against the stick as it
        // is. The batch that waits stays until the joined one is ready
        // (onPrepared), so an offer that is cancelled or refused costs
        // nothing.
        const auto into = [](const ImportRequest &r) { return r.playlist ? r.playlist->path : std::string(); };
        // Two that only read the same are not one playlist (#324); one
        // asked for without titles is the one every library has.
        const auto another = [](const ImportRequest &a, const ImportRequest &b) {
            return a.playlist && b.playlist && a.playlist->wanted && b.playlist->wanted
                   && *a.playlist->wanted != *b.playlist->wanted;
        };
        const bool oursOnly = !m_staged.empty() && m_session->pendingCount() == static_cast<int>(m_staged.size());
        if (!request.foundPlaylists.empty() && !replacesStaged) {
            // Its playlists were answered for the stick without what
            // waits: the two are not one offer (#461).
            setErrorMessage(waitingRefusal(true));
            return false;
        }
        if (oursOnly && request.rekordboxPath == m_request.rekordboxPath && request.enginePath == m_request.enginePath
            && into(request) == into(m_request) && !another(request, m_request)) {
            // The staged batch's own offer again needs nothing joined.
            if (!replacesStaged) {
                ImportRequest joined = m_request;
                for (const std::string &offered : request.offered) {
                    // Offered again by the person: no longer left out, nor
                    // out of the folder's playlists, its copies with it.
                    std::vector<std::string> again{offered};
                    if (const auto copies = m_copiesOf.find(offered); copies != m_copiesOf.end()) {
                        again.insert(again.end(), copies->second.begin(), copies->second.end());
                    }
                    for (const std::string &file : again) {
                        joined.leftOutByPerson.erase(file);
                        for (ImportPlaylist &list : joined.foundPlaylists) {
                            list.takenOut.erase(file);
                        }
                    }
                    joined.leftOutForRoom.erase(offered);
                }
                if (joinsFirst) {
                    // One run at one place: a batch moved to where these
                    // were put would leave the rows shown before Save. A
                    // place of its own is refused, none takes the batch's.
                    const auto placeOf = [](const ImportRequest &r) {
                        return r.playlist ? r.playlist->atIndex : std::nullopt;
                    };
                    if (placeOf(request) && placeOf(request) != placeOf(m_request)) {
                        const auto where = [this](const std::optional<int> &at) {
                            return at ? tr("at place %1").arg(*at + 1) : tr("at its end");
                        };
                        setErrorMessage(tr("The tracks waiting for Save go into \"%1\" %2; these would go %3. Add "
                                           "them at the same place, or Save first.")
                                            .arg(QString::fromStdString(m_request.playlist->path),
                                                 where(placeOf(m_request)), where(placeOf(request))));
                        return false;
                    }
                    // The new files first, the waiting ones after them: the
                    // files added last come first.
                    std::vector<std::string> order = request.offered;
                    for (const std::string &waiting : m_request.offered) {
                        if (std::find(order.begin(), order.end(), waiting) == order.end()) {
                            order.push_back(waiting);
                        }
                    }
                    joined.offered = std::move(order);
                } else {
                    for (const std::string &offered : request.offered) {
                        if (std::find(joined.offered.begin(), joined.offered.end(), offered) == joined.offered.end()) {
                            joined.offered.push_back(offered);
                        }
                    }
                }
                request = std::move(joined);
            }
            joins = true;
        } else {
            setErrorMessage(oursOnly && m_reanalysed.empty()
                                ? tr("An import into another playlist is waiting to be saved. Save it, or take "
                                                 "it back, before the next.")
                                : waitingRefusal(false));
            return false;
        }
    }
    // What waits already, so that the question about room counts only
    // what is new.
    request.waiting.clear();
    if (joins) {
        for (const QString &id : m_staged) {
            if (const auto source = m_sourceOf.find(id); source != m_sourceOf.end()) {
                request.waiting.insert(source->second);
            }
        }
    }
    request.coverReader = readCoverPictures;
    request.roomForTracksForTesting = m_roomForTracksForTesting;
    request.analysisJobs = importAnalysisJobs();
    request.analyser = analyser();
    request.date = QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")).toStdString();
    m_joining = joins;
    m_joined = joins ? m_staged : std::set<QString>();
    m_analysingAgain = false;
    m_preparing = request;
    m_cancel = application::CancellationToken();
    m_saveMetRead = false;
    setBusy(true);
    setProgress(QStringLiteral("stick"), 0, 0, {}, {}, 0.0, false);
    const ImportProgressSink progress = progressSink();
    // The files to copy ahead, once they are planned: Import now.
    if (!m_aheadPlan.empty()) {
        m_aheadPlan.clear();
        emit aheadChanged();
    }
    request.onPlanned = [self = QPointer<TrackImportController>(this),
                         offer = m_offer](std::vector<infrastructure::track_import::CopyAheadFile> files) {
        QMetaObject::invokeMethod(
            qApp,
            [self, offer, files = std::move(files)]() mutable {
                if (self && self->m_busy && self->m_offer == offer && !self->m_cancel.cancelled()) {
                    self->m_aheadPlan = std::move(files);
                    emit self->aheadChanged();
                }
            },
            Qt::QueuedConnection);
    };
    // A read, on a thread of its own (runRead(), not the pool the writes
    // use): one let go at the end (see the destructor) must not hold up
    // the end of the process.
    m_watcher.setFuture(
        runRead([request, cancel = m_cancel, progress]() { return prepareTrackImport(request, cancel, progress); }));
    return true;
}

ImportProgressSink TrackImportController::progressSink()
{
    // Passed on to this thread; one of a run that was cancelled or has
    // finished meanwhile is not shown.
    const QPointer<TrackImportController> self(this);
    const int offer = ++m_offer;
    return [self, offer](const ImportProgress &at) {
        static const char *const steps[] = {"stick", "files", "check", "analysis"};
        const QString step = QLatin1String(steps[static_cast<int>(at.step)]);
        const QString file = QString::fromStdString(at.file);
        const int done = static_cast<int>(at.done);
        const int total = static_cast<int>(at.total);
        const double fraction =
            at.barTotal > 0 ? static_cast<double>(at.barDone) / static_cast<double>(at.barTotal) : 0.0;
        const bool planned = at.barTotal > 0;
        QStringList inHand;
        for (const std::string &name : at.inHand) {
            inHand.push_back(QString::fromStdString(name));
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, offer, step, done, total, file, inHand, fraction, planned]() {
                if (self && self->m_busy && self->m_offer == offer && !self->m_cancel.cancelled()) {
                    // The one bar only goes forward, and once it has a
                    // plan it keeps it.
                    self->setProgress(step, done, total, file, inHand, std::max(self->m_progressFraction, fraction),
                                      self->m_progressPlanned || planned);
                }
            },
            Qt::QueuedConnection);
    };
}

void TrackImportController::onPrepared()
{
    const std::optional<QueuedImport> head = std::exchange(m_runningFromQueue, std::nullopt);
    const bool stopOnRequeue = std::exchange(m_stopOnRequeue, false);
    const bool saveMetRead = m_saveMetRead;
    const bool cancelled = m_cancel.cancelled() && !saveMetRead;
    // A save that began while the queue's head read the stick: the head
    // goes again, first, once that save is done, and nothing needs saying.
    const bool requeue = head && saveMetRead;
    const bool staged = stagePrepared(requeue);
    // Stopped to ask (noRoom): no failure, and the queue waits for the
    // answer as for a result.
    const bool asked = std::exchange(m_noRoomAskedNow, false);
    const bool failed = !staged && !cancelled && !asked;
    if (m_keep) {
        finishAhead(staged);
    }
    // Read after the staging: its busy ends inside it, and what that
    // wakes (Preferences switching it off) may drop the queue.
    const std::optional<ClearedQueue> cleared = std::exchange(m_clearedSinceHead, std::nullopt);
    const bool wasOpen = m_resultOpen;
    // An offer that left something to answer or to read (possible
    // duplicates, files not imported, nothing staged) holds the queue
    // until its result is closed (resultClosed()): the next offer's result
    // would take its place, and its choice with it.
    m_resultOpen = asked
                   || (staged
                       && (m_lastResult.value(QStringLiteral("possibleDuplicates")).toInt() > 0
                           || !m_lastResult.value(QStringLiteral("notImported")).toList().isEmpty()
                           || (m_lastResult.value(QStringLiteral("staged")).toInt() == 0
                               && m_lastResult.value(QStringLiteral("addedToPlaylist")).toInt() == 0)));
    if (head && failed && (cleared || (requeue && !m_experimentalEnabled))) {
        // The queue was dropped while the head ran (switched off, another
        // stick, pulled): the head goes with it, said once, by name with
        // the others, in place of its own failure, which the staging said
        // over the dropped queue's word.
        QStringList names{head->name};
        if (cleared) {
            names += cleared->names;
            sayNotImported(cleared->why, names, cleared->next);
        } else {
            sayNotImported(tr("Importing tracks was switched off in Preferences."), names, {});
        }
        emit queueChanged();
    } else if (requeue && failed) {
        m_queue.push_front(*head);
        emit queueChanged();
        if (m_queuePaused || stopOnRequeue) {
            // Stopped meanwhile (a copy that did not finish): said again,
            // with this offer among those that wait.
            stopQueue(m_queueStopWhy);
        }
    } else if (cancelled) {
        stopQueue(tr("The import was cancelled, so the queue stopped."));
    } else if (failed) {
        stopQueue(tr("The import before them did not go through, so the queue stopped: %1").arg(m_errorMessage));
    } else if (m_resultOpen != wasOpen) {
        emit queueChanged();
    }
    if (asked) {
        emit noRoomAsked();
    }
    pumpSoon();
}

bool TrackImportController::stagePrepared(bool quiet)
{
    // Kept unsaid while the offer goes back into the queue (onPrepared()):
    // telling the person to offer the files again would have them offered
    // twice.
    m_keepUnsaid = quiet;
    const auto unsaidOnlyHere = qScopeGuard([this]() { m_keepUnsaid = false; });
    QString thrown;
    PreparedImport prepared = takeResult(m_watcher, &thrown);
    const bool analysingAgain = std::exchange(m_analysingAgain, false);
    // Analyse again of the batch imports nothing new: what does not happen
    // is headed so.
    setErrorSource(analysingAgain ? QStringLiteral("reanalysis") : QStringLiteral("import"));
    setBusy(false);
    setProgress({}, 0, 0, {});
    const bool saveMetRead = std::exchange(m_saveMetRead, false);
    if (m_cancel.cancelled() && !saveMetRead) {
        return false;
    }
    // Experimental features switched off while it was prepared: nothing
    // new is staged.
    if (!allowedToStage()) {
        return false;
    }
    // A save writing now takes the batch as it was staged: the new
    // analyses come too late for it, and once it has finished there is
    // no batch left to analyse again.
    if (analysingAgain && m_session && m_session->writing()) {
        setErrorMessage(tr("The tracks were being analysed again when the stick was saved: the save took the "
                           "tracks as they were, without the new analyses."));
        return false;
    }
    const auto sayBatchChanged = [this, analysingAgain]() {
        if (analysingAgain) {
            setErrorMessage(m_staged.empty()
                                ? tr("The tracks were saved or taken back while they were being analysed again, "
                                     "so the new analyses were not used.")
                                : tr("The tracks waiting to be imported changed while they were being analysed "
                                     "again, so the new analyses were not used."));
        } else {
            setErrorMessage(tr("The import that was waiting changed while more was added to it. Offer the new "
                               "files again."));
        }
    };
    // A save can make a read of the stick fail while this was prepared.
    // That is then what is said, not a stick to check.
    if ((saveMetRead || !thrown.isEmpty() || !prepared.refusal.empty()) && m_session) {
        if (m_session->writing()) {
            setErrorMessage(m_session->writeRefusalText());
            return false;
        }
        if (m_joining && m_staged != m_joined) {
            sayBatchChanged();
            return false;
        }
    }
    if (saveMetRead) {
        setErrorMessage(analysingAgain ? tr("A save ran while the stick was being read, so the tracks were not "
                                            "analysed again. Try again.")
                                       : tr("A save ran while the stick was being read, so the files were not "
                                            "added. Offer them again."));
        return false;
    }
    if (!thrown.isEmpty()) {
        setErrorMessage(tr("The import could not be prepared: %1").arg(thrown));
        return false;
    }
    if (!prepared.refusal.empty()) {
        setErrorMessage(QString::fromStdString(prepared.refusal));
        return false;
    }
    // The stick may have started a save, or taken an edit, meanwhile.
    if (!attachSession(m_preparing.rekordboxPath, m_preparing.enginePath)) {
        return false;
    }
    // The batch this one joins has to wait as it did: saved, taken back
    // or cut down meanwhile, what was prepared holds tracks that are on
    // the stick by now, or that were just refused.
    const bool joining = m_joining;
    if (joining && m_staged != m_joined) {
        sayBatchChanged();
        return false;
    }
    // Nothing but that batch may wait.
    if (m_session->pendingCount() != (joining ? static_cast<int>(m_staged.size()) : 0)) {
        setErrorMessage(tr("Edits were staged while the import was being prepared. Save or discard them, "
                                       "then import again."));
        return false;
    }
    // Not every file fits, and the person has not answered yet: asked,
    // with nothing staged, and the batch that waits left as it is.
    if (prepared.ask && prepared.noRoom) {
        const ImportNoRoom &noRoom = *prepared.noRoom;
        m_noRoomRequest = m_preparing;
        m_noRoom = QVariantMap{{QStringLiteral("fit"), noRoom.fit},
                               {QStringLiteral("left"), noRoom.left},
                               {QStringLiteral("needBytes"), static_cast<qulonglong>(noRoom.needBytes)},
                               {QStringLiteral("roomLeftBytes"), static_cast<qulonglong>(noRoom.roomLeftBytes)},
                               {QStringLiteral("reserveBytes"), static_cast<qulonglong>(noRoom.reserveBytes)},
                               {QStringLiteral("onStick"), noRoom.onStick},
                               {QStringLiteral("anythingFits"), noRoom.anythingFits}};
        m_noRoomAskedNow = true;
        emit noRoomChanged();
        return false;
    }
    if (joining && !prepared.staged.changes.empty()) {
        // The joined batch holds everything the waiting one does: that
        // one goes now, and its place is taken at once below (in order:
        // staging over it by id would leave the old changes where they
        // stood, the move of the run before the tracks added to it).
        // What could refuse the staging below (a save writing, another
        // editor's changes, a lock) is ruled out by the batch that
        // waited having been staged here.
        dropStagedBatch();
        if (m_session->pendingCount() > 0) {
            setErrorMessage(tr("The import that waits could not be taken back to add to it."));
            return false;
        }
    }
    m_request = m_preparing;
    // "Import what fits" answered this offer only: an offer joined to the
    // batch later, or its possible duplicates taken in, is asked again
    // about what is new. What was let go now is not asked about again.
    m_request.importWhatFits = false;
    if (prepared.noRoom) {
        m_request.leftOutForRoom.insert(prepared.noRoom->leftFiles.begin(), prepared.noRoom->leftFiles.end());
    }

    m_possibleDuplicates = prepared.possibleDuplicates;
    QVariantList notImported;
    for (const LeftOut &left : prepared.notImported) {
        notImported << QVariantMap{{QStringLiteral("name"), QFileInfo(QString::fromStdString(left.sourceFile)).fileName()},
                                   {QStringLiteral("why"), QString::fromStdString(left.why)},
                                   {QStringLiteral("onStick"), left.onStick},
                                   {QStringLiteral("noRoom"), left.noRoom},
                                   {QStringLiteral("needBytes"), static_cast<qulonglong>(left.needBytes)}};
    }
    // The entries of the folder's playlists that do not go in, and the
    // playlists not made at all (#461), each with why.
    QVariantList entriesLeftOut;
    for (const EntryLeftOut &left : prepared.staged.entriesLeftOut) {
        entriesLeftOut << QVariantMap{{QStringLiteral("playlist"), QString::fromStdString(left.playlist)},
                                      {QStringLiteral("name"), QFileInfo(QString::fromStdString(left.sourceFile)).fileName()},
                                      {QStringLiteral("why"), QString::fromStdString(left.why)}};
    }
    QStringList playlistsWritten;
    for (const std::string &written : prepared.staged.playlistsWritten) {
        playlistsWritten << QString::fromStdString(written);
    }
    QVariantList playlistsNotMade;
    for (const StagedImport::PlaylistNotMade &notMade : prepared.staged.playlistsNotMade) {
        playlistsNotMade << QVariantMap{{QStringLiteral("playlist"), QString::fromStdString(notMade.playlist)},
                                        {QStringLiteral("why"), QString::fromStdString(notMade.why)}};
    }
    // Imported what fits: what was left out for want of room, said up front.
    QVariantMap noRoomResult;
    if (prepared.noRoom) {
        noRoomResult = QVariantMap{{QStringLiteral("fit"), prepared.noRoom->fit},
                                   {QStringLiteral("left"), prepared.noRoom->left},
                                   {QStringLiteral("needBytes"), static_cast<qulonglong>(prepared.noRoom->needBytes)},
                                   {QStringLiteral("roomLeftBytes"), static_cast<qulonglong>(prepared.noRoom->roomLeftBytes)},
                                   {QStringLiteral("reserveBytes"), static_cast<qulonglong>(prepared.noRoom->reserveBytes)}};
    }
    const QString playlist = m_request.playlist ? QString::fromStdString(m_request.playlist->path) : QString();
    // Made by the save in at least one library: for Own Recordings' playlist
    // (createWhereMissing) only where a library lacks it.
    const bool isNew = m_request.playlist && (m_request.playlist->create || !prepared.staged.createdIn.isEmpty());
    int stagedTracks = 0;
    if (!prepared.staged.changes.empty()) {
        std::set<QString> ids;
        std::set<QString> imports;
        std::set<QString> importUnits;
        for (const auto &change : prepared.staged.changes) {
            ids.insert(change->id());
            if (std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                imports.insert(change->id());
                importUnits.insert(change->unitKeys().last());
            }
        }
        // A playlist entry tied to no import is a track of the stick's.
        std::set<QString> existing;
        for (const auto &change : prepared.staged.changes) {
            if (std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
                bool tied = false;
                for (const QString &key : change->unitKeys()) {
                    tied = tied || importUnits.count(key) > 0;
                }
                if (!tied) {
                    existing.insert(change->id());
                }
            }
        }
        // Each row's source on the computer: an import's its own, a
        // track of the stick's the k-th offered file found there, as
        // staged.addedToPlaylist lists them in the entries' order.
        std::map<QString, std::string> sources;
        std::size_t existingIndex = 0;
        for (const auto &change : prepared.staged.changes) {
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                sources[change->id()] = import->sourceFile();
            } else if (existing.count(change->id()) > 0 && existingIndex < prepared.staged.addedToPlaylist.size()) {
                sources[change->id()] = prepared.staged.addedToPlaylist[existingIndex++];
            }
        }
        // attachSession() refused it already if a save writes (and said
        // why): nothing nobody asked for opens a dialog here.
        if (!m_session->stageAll(prepared.staged.changes, false)) {
            // The session said why (a lock another instance holds, a
            // browsed backup).
            setErrorMessage(tr("The import could not be staged on this stick."));
            return false;
        }
        m_sourceOf = std::move(sources);
        // A track the person took out is in no prepared batch, but its
        // copies stay tied to it: offered again, they come back with it.
        auto copiesOf = prepared.copiesOf;
        for (const auto &[file, copies] : m_copiesOf) {
            if (m_request.leftOutByPerson.count(file) > 0) {
                copiesOf.emplace(file, copies);
            }
        }
        m_copiesOf = std::move(copiesOf);
        // The batch's playlists made only if new, by their change: one that
        // lands is the stick's from then on (changeApplied).
        m_foundCreates.clear();
        for (const auto &change : prepared.staged.changes) {
            if (const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(change)) {
                m_foundCreates[made->id()] = made->playlistEdited().toStdString();
            }
        }
        // Each row's cover as a file of the app's cache folder: the list
        // is handed its path, and draws it as it draws the stick's
        // covers, through the cover cache.
        m_covers.clear();
        for (const auto &[id, jpeg] : prepared.covers) {
            if (QString file = keepCover(jpeg); !file.isEmpty()) {
                m_covers[id] = std::move(file);
            }
        }
        m_landed.clear();
        m_staged = std::move(ids);
        m_stagedImports = std::move(imports);
        m_stagedTracks = stagedTracks = static_cast<int>(m_stagedImports.size());
        m_stagedExistingIds = std::move(existing);
        m_stagedExisting = static_cast<int>(m_stagedExistingIds.size());
        m_stagedPlaylist = playlist;
        m_stagedPlaylistIsNew = isNew;
        ++m_pendingRevision;
        refreshStagedImport();
        emit pendingChanged();
    }
    QStringList followed;
    for (const std::string &name : prepared.followedGrids) {
        followed << QString::fromStdString(name);
    }
    // The staged tracks analysed from the readable part of damaged audio,
    // each named, and their count in one note; and those that go on
    // without a beat grid, each named with why.
    QVariantList damaged;
    QVariantList unanalysed;
    if (stagedTracks > 0) {
        for (const auto &change : prepared.staged.changes) {
            const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
            if (import && import->analysis() && import->analysis()->damagedAudio) {
                damaged << damagedLine(import->sourceFile(), *import->analysis()->damagedAudio);
            }
            if (import && !import->notAnalysed().empty()) {
                const std::string &why = import->notAnalysed();
                unanalysed << QVariantMap{
                    {QStringLiteral("name"), pathToQString(pathFromUtf8(import->sourceFile()).filename())},
                    {QStringLiteral("why"), QString::fromStdString(why)},
                    {QStringLiteral("againMayHelp"), NotAnalysedWhy::againMayHelp(why)},
                    {QStringLiteral("againCannotHelp"), QString::fromStdString(NotAnalysedWhy::againCannotHelp(why))}};
            }
        }
    }
    // What it means for those tracks, said in the result itself and not only after a click on "Show them":
    // they play, and have no beat grid or waveform on the stick (#153).
    QString unanalysedNote;
    if (!unanalysed.isEmpty()) {
        const int count = static_cast<int>(unanalysed.size());
        int mayHelp = 0;
        for (const QVariant &track : std::as_const(unanalysed)) {
            mayHelp += track.toMap().value(QStringLiteral("againMayHelp")).toBool() ? 1 : 0;
        }
        unanalysedNote = count == 1 ? tr("1 track is imported without being analysed. It plays, but has no beat "
                                         "grid or waveform there.")
                                    : tr("%1 tracks are imported without being analysed. They play, but have no "
                                         "beat grid or waveform there.")
                                          .arg(count);
        unanalysedNote += QLatin1Char(' ');
        if (mayHelp == count) {
            unanalysedNote += count == 1 ? tr("Analyse again may give it these; so may importing it again later.")
                                         : tr("Analyse again may give them these; so may importing them again later.");
        } else if (mayHelp == 0) {
            unanalysedNote += count == 1 ? tr("Analysing again cannot help: the reason lies in the audio file itself.")
                                         : tr("Analysing again cannot help: the reasons lie in the audio files themselves.");
        } else {
            unanalysedNote += tr("Analyse again may help %1 of them; for the rest the reason lies in the audio files "
                                 "themselves.")
                                  .arg(mayHelp);
        }
    }
    m_lastResult = QVariantMap{
        {QStringLiteral("unanalysedNote"), unanalysedNote},
        {QStringLiteral("staged"), stagedTracks},
        // Of those, on the stick already: listed where they are, not copied.
        {QStringLiteral("inPlace"), stagedTracks > 0 ? prepared.inPlace : 0},
        {QStringLiteral("addedToPlaylist"), stagedTracks > 0 || !prepared.staged.changes.empty()
                                                ? static_cast<int>(prepared.staged.addedToPlaylist.size())
                                                : 0},
        {QStringLiteral("analysed"), prepared.analysed},
        {QStringLiteral("withGrid"), prepared.withGrid},
        {QStringLiteral("followedGrids"), followed},
        {QStringLiteral("megabytes"), static_cast<double>(prepared.bytesToCopy) / (1024.0 * 1024.0)},
        {QStringLiteral("playlist"), playlist},
        {QStringLiteral("playlistIsNew"), isNew},
        {QStringLiteral("note"), QString::fromStdString(prepared.staged.note)},
        {QStringLiteral("notImported"), notImported},
        {QStringLiteral("noRoom"), noRoomResult},
        {QStringLiteral("damagedTracks"), damaged},
        {QStringLiteral("damagedNote"), QString::fromStdString(damagedAudioNote(static_cast<int>(damaged.size())))},
        {QStringLiteral("unanalysedTracks"), unanalysed},
        {QStringLiteral("possibleDuplicates"), static_cast<int>(prepared.possibleDuplicates.size())},
        {QStringLiteral("entriesLeftOut"), entriesLeftOut},
        {QStringLiteral("playlistsNotMade"), playlistsNotMade},
        {QStringLiteral("playlistsWritten"), playlistsWritten},
    };
    emit resultReady();
    return true;
}

bool TrackImportController::analyseUnanalysedAgain()
{
    setErrorSource(QStringLiteral("reanalysis"));
    setErrorMessage({});
    if (!allowedToStage()) {
        return false;
    }
    // Only the tracks analysing again may help are analysed again: every
    // analysis of the batch that has its grid is kept, and so is the
    // reason of a track the file itself keeps from one. The batch is
    // prepared again from its own offer, so what is staged is still one
    // batch checked against the stick as it is.
    std::map<std::string, std::shared_ptr<const ImportAnalysis>> kept;
    std::map<std::string, std::string> keptReasons;
    bool any = false;
    bool anyNamed = false;
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
            if (!import || m_stagedImports.count(import->id()) == 0) {
                continue;
            }
            const std::string &why = import->notAnalysed();
            if (NotAnalysedWhy::againMayHelp(why)) {
                any = true;
            } else if (import->analysis() && import->analysis()->provenance) {
                // A grid, or none found in the whole file (its waveform
                // goes on with it).
                kept.emplace(import->sourceFile(), import->analysis());
            } else if (!why.empty()) {
                keptReasons.emplace(import->sourceFile(), why);
            }
            anyNamed = anyNamed || !why.empty();
        }
    }
    if (!any) {
        setErrorMessage(anyNamed ? tr("Analysing again cannot help the tracks without a beat grid: for each, "
                                      "the reason lies in its audio file itself (no beat in it, no audio, damage "
                                      "or a broken file), not in how it was read.")
                                 : tr("No track waiting to be imported is without a beat grid."));
        return false;
    }
    // The tracks copied ahead would be saved as the batch is now, while
    // this run prepares it anew over the same changes: let go of first.
    // Still written out: once that has ended (finishAhead()).
    if (m_ahead && m_aheadFlushing) {
        m_aheadLater = AheadLater::AnalyseAgain;
        return true;
    }
    if (m_ahead && m_aheadAwaiting) {
        dropAhead();
    }
    ImportRequest again = m_request;
    // The batch as it is staged: nothing new to ask about room for.
    again.importWhatFits = true;
    again.analysedBefore = std::move(kept);
    again.notAnalysedBefore = std::move(keptReasons);
    // The batch staged waits until the new one is ready, as for its
    // possible duplicates: a start refused or cancelled leaves it as it
    // was.
    if (!start(std::move(again), true)) {
        return false;
    }
    m_analysingAgain = true;
    return true;
}

void TrackImportController::dropStaged()
{
    // The person takes the import back: a look for its playlists too.
    cancelPlaylistLook();
    dropStagedBatch();
}

void TrackImportController::dropStagedBatch()
{
    if (m_session && !m_staged.empty() && !m_session->writing()) {
        const QStringList ids(m_staged.begin(), m_staged.end());
        m_session->unstageAll(ids);
    }
    forgetStaged();
}

bool TrackImportController::analyseAgain(const QString &rekordboxPath, const QString &enginePath,
                                        const QString &playlist, const QStringList &titles)
{
    std::vector<std::string> wanted;
    for (const QString &title : titles) {
        wanted.push_back(title.toStdString());
    }
    return startReanalysis(rekordboxPath, enginePath, playlist, wanted, {});
}

bool TrackImportController::analyseTrackAgain(const QString &rekordboxPath, const QString &enginePath,
                                             const QString &filePath)
{
    if (filePath.isEmpty()) {
        setErrorSource(QStringLiteral("reanalysis"));
        setErrorMessage(tr("This track has no audio file on the stick to analyse again."));
        return false;
    }
    return startReanalysis(rekordboxPath, enginePath, {}, {}, filePath);
}

bool TrackImportController::replaceUnreadableAnalyses()
{
    if (m_unreadable.empty()) {
        return false;
    }
    const ReanalysisRequest last = m_reanalysing;
    return startReanalysis(last.rekordboxPath, last.enginePath, QString::fromStdString(last.playlist),
                           last.playlistTitles, QString::fromStdString(last.filePath), m_unreadable, true);
}

bool TrackImportController::repairAnalyses(const QString &rekordboxPath, const QString &enginePath,
                                           const QStringList &files)
{
    std::set<std::string> only;
    for (const QString &file : files) {
        only.insert(file.toStdString());
    }
    return !only.empty() && startReanalysis(rekordboxPath, enginePath, {}, {}, {}, only);
}

QString TrackImportController::trackReanalysisKey(const QString &filePath)
{
    return QChar(0x1f) + filePath;
}

QString TrackImportController::playlistReanalysisKey(const QString &playlist, const QStringList &titles)
{
    return titles.isEmpty() ? playlist : QChar(0x1e) + titles.join(QChar(0x1e));
}

QString TrackImportController::reanalysingTrack() const
{
    if (!m_reanalysisRunning || m_reanalysingTrack.isEmpty()) {
        return {};
    }
    return pathToQString(pathFromUtf8(m_reanalysingTrack.toStdString()).filename());
}

bool TrackImportController::startReanalysis(const QString &rekordboxPath, const QString &enginePath,
                                            const QString &playlist, const std::vector<std::string> &titles,
                                            const QString &filePath,
                                            const std::set<std::string> &onlyFiles, bool replaceUnreadable)
{
    setErrorSource(QStringLiteral("reanalysis"));
    setErrorMessage({});
    if (!allowedToStage()) {
        return false;
    }
    if (m_busy) {
        setErrorMessage(m_reanalysisRunning
                            ? tr("Tracks are being analysed again already.")
                            : tr("An import is being prepared. Analyse again when it has finished."));
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    ReanalysisRequest request;
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    request.playlist = playlist.toStdString();
    request.playlistTitles = titles;
    request.filePath = filePath.toStdString();
    request.onlyFiles = onlyFiles;
    request.replaceUnreadable = replaceUnreadable;
    request.analysisJobs = importAnalysisJobs();
    request.analyser = analyser();
    request.cueFollowThresholdMs = storedCueFollowThresholdMs(openSeabassSettings());
    m_reanalysing = request;
    m_reanalysingPlaylist = playlist;
    m_reanalysingTrack = filePath;
    m_reanalysisRunning = true;
    m_cancel = application::CancellationToken();
    m_saveMetRead = false;
    setBusy(true);
    setProgress(QStringLiteral("stick"), 0, 0, {}, {}, 0.0);
    const ImportProgressSink progress = progressSink();
    m_reanalysisWatcher.setFuture(
        runRead([request, cancel = m_cancel, progress]() { return prepareReanalysis(request, cancel, progress); }));
    return true;
}

void TrackImportController::onReanalysed()
{
    QString thrown;
    PreparedReanalysis prepared = takeResult(m_reanalysisWatcher, &thrown);
    // What the run's changes are kept under: its playlist, or the one
    // track's own key.
    const QString track = m_reanalysingTrack;
    QStringList titles;
    for (const std::string &title : m_reanalysing.playlistTitles) {
        titles << QString::fromStdString(title);
    }
    const QString playlist =
        track.isEmpty() ? playlistReanalysisKey(m_reanalysingPlaylist, titles) : trackReanalysisKey(track);
    const QString playlistName = std::exchange(m_reanalysingPlaylist, {});
    m_reanalysingTrack.clear();
    m_reanalysisRunning = false;
    setErrorSource(QStringLiteral("reanalysis"));
    setBusy(false);
    setProgress({}, 0, 0, {});
    const bool saveMetRead = std::exchange(m_saveMetRead, false);
    if ((m_cancel.cancelled() && !saveMetRead) || !allowedToStage()) {
        return;
    }
    // As in onPrepared(): the save is what is said, not a read it broke.
    if ((saveMetRead || !thrown.isEmpty() || !prepared.refusal.empty()) && m_session && m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return;
    }
    if (saveMetRead) {
        setErrorMessage(tr("A save ran while the stick was being read, so the tracks were not analysed again. "
                           "Try again."));
        return;
    }
    if (!thrown.isEmpty()) {
        setErrorMessage(tr("The tracks could not be analysed: %1").arg(thrown));
        return;
    }
    if (!prepared.refusal.empty()) {
        setErrorMessage(QString::fromStdString(prepared.refusal));
        return;
    }
    // The stick may have started a save meanwhile.
    if (!attachSession(m_reanalysing.rekordboxPath, m_reanalysing.enginePath)) {
        return;
    }
    // A track whose Restore original analysis waits to be saved keeps
    // waiting: the two would write over each other in one save, and the
    // restore's own staging refuses the same the other way round.
    const QStringList waiting = m_session->pendingIds();
    const std::string stickRoot = m_session->stickRoot().toStdString();
    std::erase_if(prepared.changes, [&](const std::shared_ptr<ReanalyseTrackChange> &change) {
        if (analysisStagedAs(waiting, RestoreAnalysisChange::idFor(change->stickPath()), change->stickPath(), stickRoot).isEmpty()) {
            return false;
        }
        prepared.leftAlone.push_back({change->audioFile(), "Restore original analysis of it waits to be saved: save "
                                                           "it or take it back first"});
        return true;
    });
    if (!prepared.changes.empty()) {
        std::vector<std::shared_ptr<PendingChange>> changes(prepared.changes.begin(), prepared.changes.end());
        if (!m_session->stageAll(std::move(changes), false)) {
            // The session said why (a lock another instance holds, another
            // page's edits, a browsed backup).
            setErrorMessage(tr("The new analyses could not be staged on this stick."));
            return;
        }
        for (const auto &change : prepared.changes) {
            // Staged before under another spelling of the file: this one now.
            const QString earlier = analysisStagedAs(waiting, change->id(), change->stickPath(), stickRoot);
            if (!earlier.isEmpty() && earlier != change->id()) {
                m_reanalysed.erase(earlier);
                m_session->unstage(earlier);
            }
            m_reanalysed[change->id()] = playlist;
        }
        // This run's changes take the place of earlier ones of the same
        // track (the session replaced those); the rest still wait, and
        // their switches stay reachable.
        std::erase_if(m_reviewed, [&](const auto &earlier) {
            return std::any_of(prepared.changes.begin(), prepared.changes.end(),
                               [&](const auto &change) { return change->id() == earlier->id(); });
        });
        m_reviewed.insert(m_reviewed.end(), prepared.changes.begin(), prepared.changes.end());
        ++m_pendingRevision;
        emit pendingChanged();
    }
    pruneCueReview();
    int cueTracks = 0;
    int cuesToMove = 0;
    int autoTracks = 0;
    int autoCues = 0;
    int tooMuch = 0;
    for (const auto &change : prepared.changes) {
        const auto plan = change->cueReview().following();
        const int moves = static_cast<int>(plan.moves.size());
        cueTracks += moves > 0 ? 1 : 0;
        cuesToMove += moves;
        // As the worker decided, by the request's threshold.
        if (change->movesOnTheirOwnUnderMs() > 0) {
            ++autoTracks;
            autoCues += moves;
        }
        tooMuch += change->cueReview().gridTooDifferent() ? 1 : 0;
    }
    // The tracks analysed again from the readable part of damaged audio:
    // only those whose change was staged, each named, and their count.
    QVariantList damaged;
    for (const auto &change : prepared.changes) {
        if (change->analysis() && change->analysis()->damagedAudio) {
            damaged << damagedLine(change->audioFile(), *change->analysis()->damagedAudio);
        }
    }
    m_unreadable = std::set<std::string>(prepared.unreadable.begin(), prepared.unreadable.end());
    QVariantList leftAloneTracks;
    for (const LeftOut &left : prepared.leftAlone) {
        leftAloneTracks << QVariantMap{{QStringLiteral("name"), pathToQString(pathFromUtf8(left.sourceFile).filename())},
                                       {QStringLiteral("why"), QString::fromStdString(left.why)},
                                       {QStringLiteral("unreadable"), m_unreadable.contains(left.sourceFile)},
                                       {QStringLiteral("exportAgain"), left.exportAgain}};
    }
    QVariantList pioneerWithoutFiles;
    for (const std::string &file : prepared.pioneerWithoutFiles) {
        pioneerWithoutFiles << QVariantMap{{QStringLiteral("name"), pathToQString(pathFromUtf8(file).filename())}};
    }
    m_lastReanalysis = QVariantMap{
        {QStringLiteral("pioneerWithoutFiles"), pioneerWithoutFiles},
        {QStringLiteral("unreadableTracks"), static_cast<int>(m_unreadable.size())},
        // The key, for Take back; on screen it is playlistName.
        {QStringLiteral("playlist"), playlist},
        {QStringLiteral("playlistName"), playlistName},
        {QStringLiteral("track"),
         track.isEmpty() ? QString() : pathToQString(pathFromUtf8(track.toStdString()).filename())},
        {QStringLiteral("analysed"), static_cast<int>(prepared.changes.size())},
        {QStringLiteral("leftAlone"), static_cast<int>(prepared.leftAlone.size())},
        {QStringLiteral("leftAloneTracks"), leftAloneTracks},
        {QStringLiteral("damagedTracks"), damaged},
        {QStringLiteral("damagedNote"), QString::fromStdString(damagedAudioNote(static_cast<int>(damaged.size())))},
        {QStringLiteral("cueTracks"), cueTracks},
        {QStringLiteral("cuesToMove"), cuesToMove},
        {QStringLiteral("autoCueTracks"), autoTracks},
        {QStringLiteral("autoCues"), autoCues},
        {QStringLiteral("askedCueTracks"), cueTracks - autoTracks},
        {QStringLiteral("askedCues"), cuesToMove - autoCues},
        {QStringLiteral("cueFollowThresholdMs"), m_reanalysing.cueFollowThresholdMs},
        {QStringLiteral("gridChangedTooMuch"), tooMuch},
    };
    emit cueReviewChanged();
    emit reanalysisReady();
}

void TrackImportController::dropReanalysis(const QString &playlist, const QStringList &titles)
{
    const QString key = playlistReanalysisKey(playlist, titles);
    QStringList ids;
    for (const auto &[id, from] : m_reanalysed) {
        if (from == key) {
            ids << id;
        }
    }
    if (ids.isEmpty()) {
        return;
    }
    if (m_session && !m_session->writing()) {
        m_session->unstageAll(ids);
    }
}

bool TrackImportController::saveWriting() const
{
    return m_session && m_session->writing();
}

bool TrackImportController::savesInBackground() const
{
    // Only a save of nothing but this controller's import or new analysis
    // copies in the background: anything else staged keeps the modal
    // dialog, which asks and explains what those need.
    if (!m_session || m_session->writing() || m_session->pendingCount() <= 0) {
        return false;
    }
    const QStringList ids = m_session->pendingIds();
    return std::all_of(ids.begin(), ids.end(),
                       [this](const QString &id) { return m_staged.count(id) > 0 || m_reanalysed.count(id) > 0; });
}

bool TrackImportController::copying() const
{
    return m_session && m_session->writing() && m_session->writingPassively();
}

QString TrackImportController::copyText() const
{
    if (!copying()) {
        return {};
    }
    if (!m_session->stickPresent()) {
        // The session's own words for a stick that went (#229).
        return m_session->writeLabel();
    }
    const QString stick = m_session->stickName();
    const bool imports = !m_staged.empty();
    const bool analyses = !m_reanalysed.empty();
    const bool both = imports && analyses;
    const int count = copyTrackCount();
    const QStringList ids = m_session->pendingIds();
    const int changes = static_cast<int>(ids.size());
    const int total = m_session->writeTotal();
    if (total == 0) {
        if (both) {
            return count == 1 ? tr("Preparing to write 1 track to %1").arg(stick)
                              : tr("Preparing to write %1 tracks to %2").arg(count).arg(stick);
        }
        if (imports && copiesNothing()) {
            return count == 1 ? tr("Preparing to add 1 track to the libraries on %1").arg(stick)
                              : tr("Preparing to add %1 tracks to the libraries on %2").arg(count).arg(stick);
        }
        if (imports) {
            return count == 1 ? tr("Preparing to copy 1 track to %1").arg(stick)
                              : tr("Preparing to copy %1 tracks to %2").arg(count).arg(stick);
        }
        return count == 1 ? tr("Preparing to write the new analysis of 1 track to %1").arg(stick)
                          : tr("Preparing to write the new analyses of %1 tracks to %2").arg(count).arg(stick);
    }
    // The save's units: the undo copies first, then one per change, then
    // the commit (LibraryEditSession::save()).
    const int backupUnits = std::max(0, total - 1 - changes);
    const int current = m_session->writeCurrent();
    if (current < backupUnits) {
        return tr("Saving an undo copy on %1").arg(stick);
    }
    const int done = current - backupUnits;
    if (done >= changes) {
        return tr("Committing changes to %1").arg(stick);
    }
    // The tracks of this controller among the changes up to the one being
    // written: other changes of the batch (a playlist made for it) do not
    // count as tracks.
    int n = 0;
    for (int i = 0; i <= done && i < changes; ++i) {
        if (m_stagedImports.count(ids[i]) > 0 || m_stagedExistingIds.count(ids[i]) > 0
            || m_reanalysed.count(ids[i]) > 0) {
            ++n;
        }
    }
    n = std::clamp(n, 1, std::max(1, count));
    if (both) {
        return tr("Writing track %1 of %2 to %3").arg(n).arg(count).arg(stick);
    }
    return imports && copiesNothing() ? tr("Adding track %1 of %2 to the libraries on %3").arg(n).arg(count).arg(stick)
         : imports ? tr("Copying track %1 of %2 to %3").arg(n).arg(count).arg(stick)
                   : tr("Writing new analysis %1 of %2 to %3").arg(n).arg(count).arg(stick);
}

bool TrackImportController::copiesNothing() const
{
    if (!m_session || m_stagedImports.empty()) {
        return false;
    }
    for (const auto &change : m_session->pendingChanges()) {
        const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
        if (import && m_stagedImports.count(import->id()) > 0 && !import->inPlace()) {
            return false;
        }
    }
    return true;
}

int TrackImportController::copyTrackCount() const
{
    // Tracks: the imported ones and those the stick has, put on the
    // playlist. A playlist made for the batch is not a track. An import and
    // new analyses saved together count both.
    return (!m_staged.empty() ? m_stagedTracks + m_stagedExisting : 0) + copyAnalysisCount();
}

int TrackImportController::copyAnalysisCount() const
{
    return static_cast<int>(m_reanalysed.size());
}

QString TrackImportController::copyRefusal() const
{
    return copying() ? m_session->writeRefusalText() : QString();
}

QString TrackImportController::stickJobRefusal() const
{
    // A full stick backup or a restore has the stick (#342): it takes no
    // .write.lock, so the copy ahead asks its gate. Refused before a file is
    // copied, in the job's own words.
    if (!m_session) {
        return {};
    }
    const QString any = !m_preparing.rekordboxPath.isEmpty() ? m_preparing.rekordboxPath : m_preparing.enginePath;
    if (any.isEmpty()) {
        return {};
    }
    const auto job = infrastructure::StickJobGate::instance().jobAt(
        pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(any.toStdString())));
    if (!job) {
        return {};
    }
    return tr("Not imported: ")
        + EditSessionRegistry::jobRefusalSentence(QString::fromStdString(job->purpose), m_session->stickName(),
                                                  QStringLiteral("import"));
}

namespace
{
// A stick an import writes to came or went (StickImportMarks): the pages'
// Back Up Now and Restore ask again. From any thread.
void announceImportMarkChange()
{
    QMetaObject::invokeMethod(
        EditSessionRegistry::instance(), [] { EditSessionRegistry::instance()->announceStickJobChange(); },
        Qt::QueuedConnection);
}
}  // namespace

TrackImportController::HeldStickLocks
TrackImportController::heldWithImportMark(std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> locks,
                                          const std::filesystem::path &stickRoot,
                                          std::shared_ptr<void> sourceReads)
{
    // The mark goes with the last owner of the locks, right after them,
    // and the mark of the places read (sourceReads) with it.
    auto mark = std::make_shared<infrastructure::track_import::StickImportMarks::Scope>(
        infrastructure::track_import::StickImportMarks::instance().mark(stickRoot));
    announceImportMarkChange();
    using Locks = std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>>;
    return HeldStickLocks(new Locks(std::move(locks)), [mark, sourceReads = std::move(sourceReads)](Locks *held) mutable {
        delete held;
        mark->reset();
        sourceReads.reset();
        announceImportMarkChange();
    });
}

void TrackImportController::syncSaveImportMark()
{
    // A save copies the tracks this import staged (in the background or
    // not): a backup or a restore of the stick does not start meanwhile
    // (#342). Taken when such a save starts with tracks to import, kept
    // until it ends.
    const bool copiesTracks = m_session && m_session->writing();
    const bool wanted = copiesTracks && (m_saveImportMark.active() || !m_staged.empty());
    if (wanted == m_saveImportMark.active()) {
        return;
    }
    if (wanted) {
        m_saveImportMark =
            infrastructure::track_import::StickImportMarks::instance().mark(pathFromQString(m_session->stickRoot()));
    } else {
        m_saveImportMark.reset();
    }
    announceImportMarkChange();
}

bool TrackImportController::canImportNow() const
{
    return m_busy && !m_cancel.cancelled() && !m_keep && !m_ahead && m_aheadEnding == 0 && !m_aheadPlan.empty()
        && !m_joining && !m_analysingAgain && !m_reanalysisRunning && m_session && !m_session->writing()
        && m_session->pendingCount() == 0 && m_session->stickPresent() && stickJobRefusal().isEmpty();
}

bool TrackImportController::importNow()
{
    using infrastructure::track_import::CopyAhead;
    setErrorSource(QStringLiteral("import"));
    if (const QString job = stickJobRefusal(); !job.isEmpty()) {
        setErrorMessage(job);
        return false;
    }
    if (!canImportNow()) {
        setErrorMessage(
            tr("The tracks cannot be copied now: the stick is busy, or "
               "edits wait to be saved. They "
               "are copied when you save."));
        return false;
    }
    if (!allowedToStage()) {
        return false;
    }
    if (const QString running = refuseIfDjSoftwareRunning(); !running.isEmpty()) {
        setErrorMessage(running);
        return false;
    }
    // The files are read where they are: not from a stick a restore or a
    // copy is replacing (#342).
    QStringList aheadSources;
    for (const auto &file : m_aheadPlan) {
        aheadSources << pathToQString(file.source);
        if (const auto root = infrastructure::StickJobGate::instance().readRefusedRoot(file.source)) {
            const auto job = infrastructure::StickJobGate::instance().jobAt(file.source);
            const QString why = job && job->purpose == "clone"
                ? tr("Not imported: Seabass is copying a library onto %1, which these tracks are copied from, right "
                     "now. Nothing was copied. Import them when that copy is done.")
                : tr("Not imported: Seabass is restoring a backup to %1, which these tracks are copied from, right "
                     "now. Nothing was copied. Import them when the restore is done.");
            setErrorMessage(why.arg(EditSessionRegistry::instance()->jobStickName(QString::fromStdString(*root))));
            return false;
        }
    }
    const QString any = !m_preparing.rekordboxPath.isEmpty() ? m_preparing.rekordboxPath : m_preparing.enginePath;
    const QString stick = m_session->stickName();
    // One writer at a time: the lock is held from the first file copied
    // until the save that takes them has ended (saveAhead()), or they are
    // taken off (dropAhead()).
    std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> taken;
    try {
        taken = infrastructure::backup::acquireStickLocks(
            {infrastructure::backup::backupDirForCatalogPath(any.toStdString())});
    } catch (const infrastructure::backup::StickBusyError &) {
        setErrorMessage(tr("Another Seabass task is writing to %1, so the tracks "
                           "cannot be copied now. They are "
                           "copied when you save, once that task has finished.")
                            .arg(stick));
        return false;
    } catch (const std::exception &) {
        setErrorMessage(tr("The tracks cannot be copied to %1 now: Seabass could not make the file on it that keeps "
                           "other writers away while it writes. They are copied when you save; if Save fails "
                           "too, check that %1 can be written to.")
                            .arg(stick));
        return false;
    }
    // For as long as the lock is held, by whoever has it last (this copy,
    // the save it is handed to, the thread that takes the files off), a
    // backup or a restore of this stick does not start (#342).
    //
    // And for as long as it lives, a restore onto a stick its files are
    // read from does not start either: the copy reads them, then the save
    // it is handed to, and on Windows a file held open there would fail
    // the restore halfway (#342). The mark goes with the locks, so it
    // follows them through the hand-off to the save and to the thread
    // that takes the files off.
    auto locks = heldWithImportMark(
        std::move(taken), pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(any.toStdString())),
        EditSessionRegistry::instance()->holdSaveReadingFrom(aheadSources,
                                                             EditSessionRegistry::SourceReader::CopyAhead));
    const int run = ++m_aheadRun;
    CopyAhead::Options options;
    options.onStick = [self = QPointer<TrackImportController>(this), run](std::size_t) {
        QMetaObject::invokeMethod(
            qApp,
            [self, run]() {
                if (self && self->m_ahead && self->m_aheadRun == run) {
                    self->m_aheadOnStick = static_cast<int>(self->m_ahead->onStickCount());
                    emit self->aheadChanged();
                }
            },
            Qt::QueuedConnection);
    };
    if (m_aheadOptionsForTesting) {
        m_aheadOptionsForTesting(options);
    }
    auto ahead = std::make_shared<CopyAhead>(
        pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(any.toStdString())),
        m_aheadPlan,
        std::move(options));
    if (const std::string refusal = ahead->start(); !refusal.empty()) {
        setErrorMessage(QString::fromStdString(refusal));
        // Nothing was copied: it goes, and the lock with it, here.
        ahead.reset();
        locks.reset();
        return false;
    }
    m_ahead = std::move(ahead);
    m_aheadLocks = std::move(locks);
    m_aheadFiles = m_aheadPlan;
    m_keep = true;
    m_aheadOnStick = 0;
    m_aheadCancelled = false;
    holdSaves(true);
    emit aheadChanged();
    return true;
}

void TrackImportController::finishAhead(bool staged)
{
    m_keep = false;
    if (!m_ahead) {
        return;
    }
    if (!staged || m_stagedImports.empty() || !m_session || !m_session->stickPresent()) {
        if (staged && !m_stagedImports.empty() && m_session && !m_session->stickPresent()) {
            dropAhead(tr("%1 was removed while the tracks were copied ahead, so "
                         "nothing was saved. The import "
                         "waits for Save: plug %1 back in, then press Save.")
                          .arg(m_session->stickName()));
        } else {
            dropAhead();
        }
        return;
    }
    m_aheadFlushing = true;
    m_aheadCancelled = false;
    m_aheadLater = AheadLater::Nothing;
    emit aheadChanged();
    m_aheadFlush = runAhead(
        [ahead = m_ahead, hook = m_aheadFlushForTesting]() mutable {
            // Let go of the copy before the task ends, not when the task
            // is deleted: the controller's destructor waits for that end.
            const auto held = std::move(ahead);
            held->wait();
            if (held->cancelRequested()) {
                return QString();
            }
            if (hook) {
                if (const std::string failed = hook(); !failed.empty()) {
                    return QString::fromStdString(failed);
                }
            }
            if (held->cancelRequested()) {
                return QString();
            }
            return QString::fromStdString(held->flush());
        },
        [this](const QString &flushError) {
            m_aheadFlushing = false;
            m_aheadFlush = {};
            // Asked while the flush ran: what follows does it, whether the
            // copy is saved or let go.
            const AheadLater later = std::exchange(m_aheadLater, AheadLater::Nothing);
            if (std::exchange(m_aheadCancelled, false)) {
                dropAheadThen({}, later);
                return;
            }
            if (!flushError.isEmpty()) {
                // Its own words: what, why, what next. The batch still
                // waits for a normal Save.
                dropAheadThen(flushError, later);
                return;
            }
            if (!m_ahead) {
                return;
            }
            // A copy that stopped short (the stick full, or not
            // answering): a save now would meet the same.
            if (const std::string stopped = m_ahead->stopped(); !stopped.empty()) {
                dropAheadThen(QString::fromStdString(stopped) + QLatin1Char(' ')
                                      + tr("Nothing was saved, and the tracks copied ahead were taken off again. "
                                           "The import waits for Save."),
                              later);
                return;
            }
            if (!m_session) {
                dropAhead();
                return;
            }
            if (!m_session->stickPresent()) {
                dropAheadThen(tr("%1 was removed while the tracks copied ahead were written out, so nothing "
                                     "was saved. The import waits for Save: plug %1 back in, then press Save.")
                                      .arg(m_session->stickName()),
                              later);
                return;
            }
            if (m_session->writing()) {
                dropAheadThen(
                    tr("Another save started while the tracks copied ahead were written out, so they were "
                       "taken off again. The import waits for Save: press Save once that save has finished."),
                    later);
                return;
            }
            // Answered while the flush ran: the person may answer as soon
            // as the result opens, which is before the flush has ended.
            // Taken back: nothing to save.
            if (m_stagedImports.empty()) {
                dropAhead();
                return;
            }
            // Taken in: prepared again with them, and saved in one save
            // (importPossibleDuplicates()); refused, its words say why.
            // Analyse again: its run prepares the batch anew, over these
            // same changes, and takes long; the copy goes first, and the
            // batch waits for Save.
            // Save pressed during the flush, before or after: that Save is
            // answered, with the batch as it was analysed. Free Up Space's
            // Save alone is no Save of the import (#471): it saves its own
            // part, and never the import before its possible duplicates
            // are answered.
            const bool freeUpAsked = m_aheadSaveAsked && m_session->owedPart() == FreeUpSpaceOwner;
            if (later == AheadLater::AnalyseAgain) {
                if (freeUpAsked) {
                    // Run once the copy is off (runOwedSave()); Analyse
                    // again goes as without the copy: while Free Up
                    // Space's ticks are staged, refused in its own words.
                    m_aheadSaveAsked = false;
                    m_aheadSaveOwed = true;
                } else if (m_aheadSaveAsked) {
                    setErrorSource(QStringLiteral("import"));
                    setErrorMessage(aheadLaterNotDone(later, true));
                    saveAhead();
                    return;
                }
                dropAheadThen({}, later);
                return;
            }
            if (later == AheadLater::TakeIn) {
                m_aheadAwaiting = true;
                if (!importPossibleDuplicates()) {
                    dropAhead();
                }
                return;
            }
            // Possible duplicates still wait for an answer: the save waits
            // for it too, so that it does not leave out tracks the person
            // still takes in. Closed already, or Save pressed: saved now.
            if (m_resultOpen && !m_possibleDuplicates.empty() && freeUpAsked) {
                m_aheadAnsweringPress = true;  // as pressed while the answer waits
            } else if (m_resultOpen && !m_possibleDuplicates.empty() && !m_aheadSaveAsked) {
                m_aheadAwaiting = true;
                emit aheadChanged();
                return;
            }
            saveAhead();
        });
}

void TrackImportController::saveAwaited()
{
    if (!std::exchange(m_aheadAwaiting, false)) {
        return;
    }
    if (!m_ahead || m_stagedImports.empty() || !m_session || m_session->writing()) {
        dropAhead();
        return;
    }
    if (!m_session->stickPresent()) {
        dropAhead(aheadGoneWhileAwaiting());
        return;
    }
    // Free Up Space's Save pressed, its part discarded before it ran:
    // nothing to save, and the answer is still awaited (#471).
    if (m_aheadAnsweringPress && m_session->owedPart() == FreeUpSpaceOwner
        && m_session->pendingCountOf(FreeUpSpaceOwner) == 0) {
        m_aheadAnsweringPress = false;
        m_aheadSaveAsked = false;
        m_session->setSaveOwed(false);
        m_aheadAwaiting = true;
        emit aheadChanged();
        return;
    }
    saveAhead();
}

QString TrackImportController::freeUpSavedWhileAwaiting() const
{
    return tr("Free Up Space's Save ran while the import waited for your answer about possible duplicates, so the "
              "tracks copied ahead to %1 were taken off again. The import waits for its own Save: press Save on "
              "this page.")
        .arg(m_session ? m_session->stickName() : QString());
}

QString TrackImportController::aheadGoneWhileAwaiting() const
{
    return tr("%1 was removed while the import waited for your answer about possible duplicates, so nothing was "
              "saved. The import waits for Save: plug %1 back in, then press Save.")
        .arg(m_session ? m_session->stickName() : QString());
}

void TrackImportController::saveAhead()
{
    std::map<std::pair<std::filesystem::path, std::filesystem::path>, std::size_t> index;
    for (std::size_t i = 0; i < m_aheadFiles.size(); ++i) {
        index.emplace(std::make_pair(m_aheadFiles[i].source, m_aheadFiles[i].destination), i);
    }
    for (const auto &change : m_session->pendingChanges()) {
        const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
        if (!import || m_stagedImports.count(import->id()) == 0) {
            continue;
        }
        const auto found =
            index.find(std::make_pair(pathFromUtf8(import->sourceFile()), pathFromUtf8(import->destinationFile())));
        if (found == index.end()) {
            continue;
        }
        if (auto copied = m_ahead->copied(found->second)) {
            import->setCopiedAhead(std::move(*copied));
        }
    }
    // The lock goes with the save, which lets go of it when it ends; this
    // copy keeps it too, until its files the save did not take are off.
    // A Save pressed meanwhile is this one.
    holdSaves(false);
    m_aheadSaveAsked = false;
    m_session->setHeldStickLocks(m_aheadLocks);
    m_aheadSaving = true;
    emit aheadChanged();
    // Which part it saves, beside Free Up Space's (#471):
    // - Free Up Space's Save pressed while the import waited for the answer
    //   about possible duplicates: Free Up Space's part alone, the import
    //   waiting on for its own Save (its copies are taken off at the end,
    //   said in freeUpSavedWhileAwaiting());
    // - the import saving for its own reason, or its own Save pressed, with
    //   Free Up Space's Save pressed too, or a Save of everything: all of it;
    // - otherwise the import's own part, Free Up Space's staying staged.
    const bool answeringPress = std::exchange(m_aheadAnsweringPress, false);
    const bool owed = m_session->saveOwed();
    const QString owedPart = m_session->owedPart();
    m_aheadForFreeUpOnly = owed && owedPart == FreeUpSpaceOwner && answeringPress;
    const QString part = m_aheadForFreeUpOnly                                          ? FreeUpSpaceOwner
                       : owed && (owedPart.isEmpty() || owedPart == FreeUpSpaceOwner) ? QString()
                                                                                       : ImportTrackChange::importOwner();
    m_session->saveInBackground(part);
    if (m_aheadSaving && m_session && !m_session->writing()) {
        m_aheadSaving = false;
        m_aheadForFreeUpOnly = false;
        if (m_session->saveOwed()) {
            m_session->setSaveOwed(false, tr("its save could not start"));
        }
        dropAhead(tr("The save could not start, so the tracks copied ahead to %1 "
                     "were taken off again. The import "
                     "waits for Save: press Save to try again.")
                      .arg(m_session->stickName()));
    }
}

QString TrackImportController::aheadLaterNotDone(AheadLater later, bool savedFirst) const
{
    if (later == AheadLater::TakeIn) {
        return savedFirst ? tr("The possible duplicates were not taken in, because Save was pressed first: "
                               "import them again once the save has finished.")
                          : tr("The possible duplicates were not taken in: import them again.");
    }
    return savedFirst ? tr("Analyse again did not run, because Save was pressed first: the tracks are saved as "
                           "they were analysed.")
                      : tr("Analyse again did not run: the tracks wait for Save as they were analysed.");
}

void TrackImportController::dropAheadThen(const QString &why, AheadLater later)
{
    // A Save pressed while the lock was held runs once the copy is let go
    // (dropAhead()), and would save while the batch is prepared again.
    const bool saveAsked = m_aheadSaveAsked;
    dropAhead(why);
    if (later == AheadLater::Nothing) {
        return;
    }
    const bool takeIn = later == AheadLater::TakeIn;
    const QString notDone = aheadLaterNotDone(later, false);
    const auto say = [this](const QString &first, const QString &then) {
        setErrorSource(QStringLiteral("import"));
        setErrorMessage(first.isEmpty() || then.isEmpty() ? first + then : first + QLatin1Char(' ') + then);
    };
    // That Save goes first, as the batch was analysed; after a failure,
    // whose words say what to do, it does not run, and this waits too.
    if (saveAsked) {
        say(why, aheadLaterNotDone(later, why.isEmpty()));
        return;
    }
    // Without the stick, or with another save writing, the batch cannot
    // be read again now.
    if (m_stagedImports.empty() || !m_session || !m_session->stickPresent() || m_session->writing()) {
        say(why, notDone);
        return;
    }
    // Prepared again, to wait for Save: the copy is gone, so nothing is
    // saved without Save.
    if (!(takeIn ? importPossibleDuplicates() : analyseUnanalysedAgain())) {
        // Refused in its own words: they follow what the copy's end said.
        // Refused without any: said as not done.
        const QString own = m_errorMessage;
        say(why, own.isEmpty() || own == why ? notDone : own);
        return;
    }
    // Its start cleared what the copy's end said.
    if (!why.isEmpty()) {
        say(why, {});
    }
}

void TrackImportController::dropAhead(const QString &why)
{
    if (!why.isEmpty()) {
        setErrorSource(QStringLiteral("import"));
        setErrorMessage(why);
    }
    m_keep = false;
    m_aheadAwaiting = false;
    m_aheadAnsweringPress = false;
    m_aheadLater = AheadLater::Nothing;
    holdSaves(false);
    // A Save pressed while the lock was held runs once it is let go;
    // not after a failure, whose words say what to do.
    const bool askedBefore = std::exchange(m_aheadSaveAsked, false);
    const bool saveAsked = askedBefore && why.isEmpty();
    if (askedBefore && !saveAsked && m_session && m_session->saveOwed() && !m_aheadSaveOwed) {
        // That Save does not run: said where it waits.
        m_session->setSaveOwed(false, why);
    }
    // What waits for Save copies from the computer again: these files go,
    // or, without the stick, are no longer held, and any import into
    // their folder sweeps them. Not while a save runs: it reads these
    // changes on its own thread, and what it takes it writes out itself.
    if (m_session && !m_session->writing()) {
        for (const auto &change : m_session->pendingChanges()) {
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                import->clearCopiedAhead();
            }
        }
    }
    m_aheadSaveOwed = m_aheadSaveOwed || saveAsked;
    auto ahead = std::move(m_ahead);
    auto locks = std::move(m_aheadLocks);
    m_ahead.reset();
    m_aheadLocks.reset();
    if (!ahead) {
        emit aheadChanged();
        if (m_aheadSaveOwed) {
            QMetaObject::invokeMethod(this, &TrackImportController::runOwedSave, Qt::QueuedConnection);
        }
        return;
    }
    ahead->cancel();
    ++m_aheadEnding;
    emit aheadChanged();
    // On a thread: the stick may be slow, or gone.
    runAhead(
        [ahead = std::move(ahead), locks = std::move(locks), hook = m_aheadRemoveForTesting]() mutable {
            try {
                ahead->wait();
                if (hook) {
                    hook();
                }
                ahead->removeCopied();
            } catch (...) {
                // A stick that went: its files stay, as an unplug leaves
                // them.
            }
            ahead.reset();
            locks.reset();
            return QString();
        },
        [this](const QString &) {
            --m_aheadEnding;
            m_aheadOnStick = 0;
            emit aheadChanged();
            runOwedSave();
            pumpSoon();
        });
}

void TrackImportController::runOwedSave()
{
    // Still taken off, or another save writes (saveFinished runs it).
    if (!m_aheadSaveOwed || m_aheadEnding > 0 || !m_session || m_session->writing()) {
        return;
    }
    m_aheadSaveOwed = false;
    // Nothing waits: no save, not even its aboutToSave.
    if (m_session->pendingCount() == 0) {
        m_session->setSaveOwed(false);
        return;
    }
    // A copy started since holds the stick: this is a Save pressed to it,
    // for the part it was pressed for (#471).
    m_session->save(m_session->owedPart());
}

void TrackImportController::holdSaves(bool on)
{
    if (!m_session) {
        return;
    }
    if (!on) {
        m_session->setSaveHandledBy({});
        return;
    }
    m_aheadSaveAsked = false;
    m_session->setSaveHandledBy([self = QPointer<TrackImportController>(this)]() {
        if (!self) {
            return;
        }
        self->m_aheadSaveAsked = true;
        self->m_aheadAnsweringPress = self->m_aheadAwaiting;
        // Answered on screen: a Save that seemed to do nothing would be
        // pressed again, or the stick pulled.
        emit self->aheadChanged();
        // Held for the answer to possible duplicates: Save is that answer.
        // Queued: this runs inside the session's own save().
        if (self->m_aheadAwaiting) {
            QMetaObject::invokeMethod(
                self.data(),
                [self]() {
                    // Not when that Save was taken back meanwhile (#650).
                    if (self && self->m_aheadSaveAsked) {
                        self->saveAwaited();
                    }
                },
                Qt::QueuedConnection);
        }
    });
}

QFuture<QString> TrackImportController::runAhead(std::function<QString()> work,
                                                 std::function<void(const QString &)> then)
{
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [watcher, then = std::move(then)]() {
        QString thrown;
        QString result = takeResult(*watcher, &thrown);
        if (!thrown.isEmpty()) {
            result = thrown;
        }
        watcher->deleteLater();
        then(result);
    });
    // Whatever the work throws becomes its result: an error, never an
    // empty answer that reads as done.
    QFuture<QString> future = QtConcurrent::run([work = std::move(work)]() -> QString {
        try {
            return work();
        } catch (const std::exception &e) {
            return tr("Copying ahead stopped with an error (%1). The tracks copied ahead were taken off again. "
                      "The import waits for Save.")
                .arg(QString::fromUtf8(e.what()));
        } catch (...) {
            return tr("Copying ahead stopped with an unknown error. The tracks copied ahead were taken off again. "
                      "The import waits for Save.");
        }
    });
    watcher->setFuture(future);
    return future;
}

void TrackImportController::cancelCopy()
{
    if (copying()) {
        m_session->cancelWrite();
    }
}

bool TrackImportController::setMoveCues(const QString &changeId, bool move)
{
    if (saveWriting()) {
        return false;
    }
    for (const auto &change : m_reviewed) {
        if (change->id() == changeId) {
            const bool was = change->moveCues();
            change->setMoveCues(move);
            if (was != move) {
                emit moveCuesChanged(changeId, move);
            }
        }
    }
    return true;
}

bool TrackImportController::setMoveCuesForAll(bool move)
{
    if (saveWriting()) {
        return false;
    }
    for (const auto &change : m_reviewed) {
        if (change->cueReview().following().moves.empty()) {
            continue;
        }
        // The person's choice for every track, those already so included.
        const bool was = change->moveCues();
        change->setMoveCues(move);
        if (was != move) {
            emit moveCuesChanged(change->id(), move);
        }
    }
    return true;
}

bool TrackImportController::movesCues(const QString &changeId) const
{
    return std::any_of(m_reviewed.begin(), m_reviewed.end(),
                       [&](const auto &change) { return change->id() == changeId && change->moveCues(); });
}

int TrackImportController::cueFollowThresholdMs() const
{
    return storedCueFollowThresholdMs(openSeabassSettings());
}

int TrackImportController::applyCueThreshold(int ms)
{
    if (saveWriting()) {
        return -1;
    }
    ms = clampedCueFollowThresholdMs(ms);
    if (ms != cueFollowThresholdMs()) {
        QSettings settings = openSeabassSettings();
        storeCueFollowThresholdMs(settings, ms);
        settings.sync();
        emit cueFollowThresholdChanged();
    }
    int keptByHand = 0;
    for (const auto &change : m_reviewed) {
        const auto plan = change->cueReview().following();
        if (plan.moves.empty()) {
            continue;
        }
        const bool follows = application::cuesFollowOnTheirOwn(plan, ms);
        const bool was = change->moveCues();
        if (change->moveCuesChosen()) {
            keptByHand += was != follows ? 1 : 0;
            continue;
        }
        change->setMoveCuesByThreshold(follows, ms);
        if (change->moveCues() != was) {
            emit moveCuesChanged(change->id(), change->moveCues());
        }
    }
    return keptByHand;
}

QVariantList TrackImportController::cueReview() const
{
    QVariantList tracks;
    for (const auto &change : m_reviewed) {
        const auto &review = change->cueReview();
        const application::CueGridPlan following = review.following();
        if (following.moves.empty()) {
            continue;
        }
        const auto rowOf = [&](const application::CueGridMove &move) {
            QVariantMap row{
                {QStringLiteral("label"), ReanalyseTrackChange::cueLabel(move.kind, move.hotCueNumber, move.isLoop)},
                {QStringLiteral("name"), QString::fromStdString(move.comment)},
                {QStringLiteral("color"), QString::fromStdString(move.color)},
                {QStringLiteral("isLoop"), move.isLoop},
                {QStringLiteral("oldText"), ReanalyseTrackChange::clockText(move.oldMs)},
                {QStringLiteral("newText"), ReanalyseTrackChange::clockText(move.newMs)},
                {QStringLiteral("diffMs"), shownMoveMs(move.oldMs, move.newMs)},
                {QStringLiteral("strip"), change->reviewStrip(move)},
            };
            if (move.isLoop) {
                row.insert(QStringLiteral("oldEndText"), ReanalyseTrackChange::clockText(move.oldEndMs));
                row.insert(QStringLiteral("newEndText"), ReanalyseTrackChange::clockText(move.newEndMs));
            }
            return row;
        };
        QVariantList rows;
        for (const application::CueGridMove &move : review.plan.moves) {
            rows << rowOf(move);
        }
        for (const application::CueGridMove &move : review.engineOwnMoves) {
            QVariantMap row = rowOf(move);
            row.insert(QStringLiteral("label"),
                       ReanalyseTrackChange::engineOwnCueLabel(move.kind, move.hotCueNumber, move.isLoop));
            rows << row;
        }
        QStringList engineStays;
        for (const domain::CuePoint &cue : review.engineOwnStay) {
            engineStays << ReanalyseTrackChange::cueLabel(cue.kind, cue.hotCueNumber, cue.isLoop)
                    + (cue.comment.empty() ? QString() : QStringLiteral(", ") + QString::fromStdString(cue.comment))
                    + QStringLiteral(", ") + ReanalyseTrackChange::clockText(cue.positionMs);
        }
        tracks << QVariantMap{
            {QStringLiteral("id"), change->id()},
            {QStringLiteral("title"), change->subject()},
            {QStringLiteral("artist"), change->artist()},
            // The track's covers and file, as the review's cover and play
            // key work from (#304): the covers as URLs, drawn through the
            // same provider the track list's rows draw them through, and
            // the ids, each by the library it belongs to (the page picks
            // the one of the library it browses).
            {QStringLiteral("artworkPaths"), urlsByLibrary(change->artworkPaths())},
            {QStringLiteral("filePath"), QString::fromStdString(change->audioFile())},
            {QStringLiteral("sourceIds"), idsByLibrary(change->sourceIds())},
            {QStringLiteral("oldBpm"), review.oldBpm},
            {QStringLiteral("newBpm"), change->analysis()->bpm},
            {QStringLiteral("moveCues"), change->moveCues()},
            {QStringLiteral("largestMoveMs"), application::largestCueMoveMs(following)},
            {QStringLiteral("offBeat"), review.plan.offBeat},
            {QStringLiteral("engineStays"), engineStays},
            {QStringLiteral("rows"), rows},
        };
    }
    return tracks;
}

QStringList TrackImportController::cueReviewTooDifferent() const
{
    QStringList titles;
    for (const auto &change : m_reviewed) {
        if (change->cueReview().gridTooDifferent()) {
            titles << change->subject();
        }
    }
    return titles;
}

int TrackImportController::reanalysisCount(const QString &playlist, const QStringList &titles) const
{
    const QString key = playlistReanalysisKey(playlist, titles);
    return static_cast<int>(std::count_if(m_reanalysed.begin(), m_reanalysed.end(),
                                          [&](const auto &entry) { return entry.second == key; }));
}

int TrackImportController::trackCountChange(const QString &playlist) const
{
    if (m_staged.empty()) {
        return 0;
    }
    if (playlist.isEmpty()) {
        return m_stagedTracks;
    }
    return playlist == m_stagedPlaylist ? m_stagedTracks + m_stagedExisting : 0;
}

bool TrackImportController::dropStagedTrack(const QString &changeId)
{
    return dropStagedTracks({changeId});
}

bool TrackImportController::dropStagedTracks(const QStringList &changeIds)
{
    setErrorSource(QStringLiteral("import"));
    setErrorMessage({});
    if (!m_session || m_session->writing()) {
        return false;
    }
    const std::set<QString> asked(changeIds.begin(), changeIds.end());
    std::vector<std::shared_ptr<PendingChange>> batch;
    std::vector<std::shared_ptr<PendingChange>> picked;
    // What goes: a new track's import with what shares its unit (its
    // playlist entry), or the entry of a track the stick has.
    std::set<QString> going;
    std::set<QString> unitKeys;
    std::set<std::string> files;
    for (const auto &change : m_session->pendingChanges()) {
        const QString id = change->id();
        if (m_staged.count(id) == 0) {
            continue;
        }
        batch.push_back(change);
        if (asked.count(id) == 0) {
            continue;
        }
        if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
            unitKeys.insert(import->unitKeys().last());
            files.insert(import->destinationFile());
        } else if (const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
            files.insert(entry->filePath());
        } else {
            continue;
        }
        going.insert(id);
        picked.push_back(change);
    }
    if (picked.empty()) {
        return false;
    }
    const auto goesWithItsImport = [&unitKeys](const PendingChange &change) {
        const QStringList keys = change.unitKeys();
        return std::any_of(keys.begin(), keys.end(), [&](const QString &key) { return unitKeys.count(key) > 0; });
    };
    for (const auto &change : batch) {
        if (std::dynamic_pointer_cast<AddToPlaylistChange>(change) && goesWithItsImport(*change)) {
            going.insert(change->id());
        }
    }
    // What stays: is there still a track in the batch? And every entry, by
    // the units it is in.
    QString nextImport;
    std::set<QString> importsLeft;
    std::map<QString, std::vector<std::shared_ptr<PendingChange>>> entriesOf;
    bool anyLeft = false;
    for (const auto &change : batch) {
        const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
        const bool entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change) != nullptr;
        if (entry) {
            for (const QString &key : change->unitKeys()) {
                entriesOf[key].push_back(change);
            }
        }
        if (going.count(change->id()) > 0) {
            continue;
        }
        if (import) {
            const QString key = import->unitKeys().last();
            importsLeft.insert(key);
            if (nextImport.isEmpty()) {
                nextImport = key;
            }
        }
        anyLeft = anyLeft || import || entry;
    }
    // The playlists made for the folder's playlist files (#461), each one
    // unit with its entries: one left with no entry goes too, and the page
    // says so; one whose import goes is tied to the next import among its
    // own entries, or stands for the stick's tracks alone.
    // Not made at all, or (a playlist of that name already on the stick)
    // left as it is.
    QStringList playlistsGone;
    QStringList playlistsKept;
    std::set<QString> foundMade;
    for (const auto &change : batch) {
        const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
        const auto its = made ? entriesOf.find(made->id()) : entriesOf.end();
        if (its == entriesOf.end()) {
            continue;  // the batch's own playlist, below
        }
        foundMade.insert(made->id());
        std::vector<std::shared_ptr<PendingChange>> entries = its->second;
        std::erase_if(entries, [&going](const auto &entry) { return going.count(entry->id()) > 0; });
        if (entries.empty()) {
            going.insert(made->id());
            (made->madeOnlyIfNew() ? playlistsGone : playlistsKept) << made->subject();
            continue;
        }
        if (!goesWithItsImport(*made)) {
            continue;
        }
        QString next;
        for (const auto &entry : entries) {
            for (const QString &key : entry->unitKeys()) {
                if (next.isEmpty() && importsLeft.count(key) > 0) {
                    next = key;
                }
            }
        }
        made->tieTo(next);
    }
    for (const auto &change : picked) {
        const auto source = m_sourceOf.find(change->id());
        if (source == m_sourceOf.end()) {
            continue;
        }
        const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change);
        const auto list = entry ? std::find_if(m_request.foundPlaylists.begin(), m_request.foundPlaylists.end(),
                                               [&](const ImportPlaylist &one) { return one.path == entry->playlist(); })
                                : m_request.foundPlaylists.end();
        if (list != m_request.foundPlaylists.end()) {
            // A track of the stick's taken out of one of the folder's
            // playlists: out of that one only (#461).
            list->takenOut.insert(source->second);
            continue;
        }
        // A track taken out of the import, with every copy of it
        // offered, so that another copy does not come in its place.
        std::vector<std::string> gone{source->second};
        if (const auto copies = m_copiesOf.find(source->second); copies != m_copiesOf.end()) {
            gone.insert(gone.end(), copies->second.begin(), copies->second.end());
        }
        for (const std::string &one : gone) {
            m_request.leftOutByPerson.insert(one);
            for (ImportPlaylist &found : m_request.foundPlaylists) {
                found.takenOut.insert(one);
            }
        }
    }
    if (!playlistsGone.isEmpty() || !playlistsKept.isEmpty()) {
        // Said on its own: the import's result is not opened again.
        QStringList note;
        if (playlistsGone.size() == 1) {
            note << tr("The playlist \"%1\" is not made either: none of its tracks is left in the import.")
                        .arg(playlistsGone.front());
        } else if (!playlistsGone.isEmpty()) {
            note << tr("These playlists are not made either, none of their tracks being left in the import: %1.")
                        .arg(playlistsGone.join(QStringLiteral(", ")));
        }
        if (playlistsKept.size() == 1) {
            note << tr("The playlist \"%1\" on the stick stays as it is: none of its tracks is left in the import.")
                        .arg(playlistsKept.front());
        } else if (!playlistsKept.isEmpty()) {
            note << tr("These playlists on the stick stay as they are, none of their tracks being left in the "
                       "import: %1.")
                        .arg(playlistsKept.join(QStringLiteral(", ")));
        }
        emit playlistsTakenBack(playlistsGone + playlistsKept, note.join(QLatin1Char(' ')));
    }
    if (!anyLeft) {
        // The last of it: the batch whole, the playlist it would make too.
        dropStagedBatch();
        return true;
    }
    for (const auto &change : batch) {
        if (const auto place = std::dynamic_pointer_cast<PlaceInPlaylistChange>(change)) {
            // The run is moved without them.
            if (!std::all_of(files.begin(), files.end(),
                             [&place](const std::string &file) { return place->leaveOut(file); })) {
                going.insert(place->id());
            }
        } else if (const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                   made && foundMade.count(made->id()) == 0 && goesWithItsImport(*made)) {
            // The playlist made for the batch goes with its first track
            // still to come, or stands alone for the stick's tracks.
            made->tieTo(nextImport);
        }
    }
    m_session->unstageAll(QStringList(going.begin(), going.end()));
    return true;
}

QString TrackImportController::suggestedPlaylistName(const QVariantList &files) const
{
    if (files.size() != 1) {
        return {};
    }
    const QUrl url = files.front().toUrl();
    const QFileInfo info(url.isLocalFile() ? url.toLocalFile() : files.front().toString());
    // Without what a playlist name may not hold in every library.
    return info.isDir() ? info.fileName().remove(QLatin1Char('/')).remove(QLatin1Char(';')).trimmed() : QString();
}

QString TrackImportController::fileDialogFilter() const
{
    QStringList patterns;
    for (const std::string &extension : domain::importableExtensions({"rekordbox", "onelibrary", "engine"})) {
        patterns << QStringLiteral("*") + QString::fromStdString(extension);
    }
    return patterns.join(QLatin1Char(' '));
}

}  // namespace seabass::gui
