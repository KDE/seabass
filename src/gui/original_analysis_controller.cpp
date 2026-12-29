// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/original_analysis_controller.hpp"

#include <QThread>
#include <QtConcurrent>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <set>

#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/analysis_settings.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changes/edited_file.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/changes/remove_unused_files_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/future_result.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

constexpr std::chrono::milliseconds LetGoAfter{1000};

// As cleanup_controller.cpp's, for the same reason it gives.
QString humanSize(std::uint64_t bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        unit++;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]);
    return QString::fromUtf8(buf);
}

// The moment a destructor gives its workers, all of them together: none
// once the app is shutting down.
std::chrono::steady_clock::time_point letGoDeadline()
{
    return std::chrono::steady_clock::now()
           + (AsyncWorkers::instance().shuttingDown() ? std::chrono::milliseconds(0) : LetGoAfter);
}

template <typename Future>
void waitUntil(const Future &future, std::chrono::steady_clock::time_point deadline)
{
    while (future.isValid() && !future.isFinished() && std::chrono::steady_clock::now() < deadline) {
        QThread::msleep(5);
    }
}

template <typename Watcher>
void waitBriefly(const Watcher &watcher)
{
    waitUntil(watcher.future(), letGoDeadline());
}

std::vector<std::string> titlesOf(const QStringList &titles)
{
    std::vector<std::string> out;
    for (const QString &title : titles) {
        out.push_back(title.toStdString());
    }
    return out;
}

QStringList listOf(const std::vector<std::string> &titles)
{
    QStringList out;
    for (const std::string &title : titles) {
        out << QString::fromStdString(title);
    }
    return out;
}

}  // namespace

OriginalAnalysisController::OriginalAnalysisController(QObject *parent) : QObject(parent)
{
    connect(&m_prepareWatcher, &QFutureWatcher<PreparedAnalysisRestore>::finished, this,
            &OriginalAnalysisController::onPrepared);
    connect(&m_countWatcher, &QFutureWatcher<int>::finished, this, &OriginalAnalysisController::onCounted);
    // A save's own store keeps the names up to date as it lands; once it
    // is over, the stick is read again in the background (an Undo puts
    // kept files back without the store, and a save may change the
    // playlists).
    auto *registry = EditSessionRegistry::instance();
    connect(registry, &EditSessionRegistry::saveFinished, this, [this](const QString &libraryId,
                                                                       const QVariantMap &summary) {
        // An Undo puts kept files back from the backup, past the store: the
        // names are listed again before the next count.
        if (summary.value(QStringLiteral("undo")).toBool()) {
            forgetKeptAnalysisNames(libraryId.toStdString());
        }
        if (const auto paths = m_warmPaths.find(libraryId); paths != m_warmPaths.end()) {
            warmKeptCounts(paths->second.first, paths->second.second);
        }
    });
    // A stick that goes takes its names along. Only the registry's current
    // MediaController is followed: the one it replaced is let go, so a
    // stick is never forgotten twice nor by a controller nobody reads.
    // (Qt::UniqueConnection cannot do this: Qt refuses it for a lambda and
    // connects nothing.)
    const auto followMedia = [this, registry]() {
        disconnect(m_followedMedia);
        if (auto *media = qobject_cast<MediaController *>(registry->mediaController())) {
            m_followedMedia = connect(media, &MediaController::stickRemoved, this,
                                      &OriginalAnalysisController::onStickRemoved);
        }
    };
    followMedia();
    connect(registry, &EditSessionRegistry::mediaControllerChanged, this, followMedia);
}

OriginalAnalysisController::~OriginalAnalysisController()
{
    // No warm is asked for again once this is going (#229).
    application::PrefetchRegistry::instance().forgetOwner(this);
    // The workers write nothing of the controller's and hold their own
    // copies of what they read: told to stop, waited for one moment, all
    // of them together, then let go. The warms too: one blocked in a read
    // of a stick that stopped answering ends only when the read does, and
    // waiting for it would hold the page's close or the quit before
    // endProcess()'s own bound (#198). One let go finishes on the pool and
    // writes only the process's caches, which take its answer or drop it.
    m_cancel.cancel();
    m_countCancel.cancel();
    for (auto &[id, cancel] : m_warmCancels) {
        cancel.cancel();
    }
    const auto deadline = letGoDeadline();
    waitUntil(m_prepareWatcher.future(), deadline);
    waitUntil(m_countWatcher.future(), deadline);
    for (const auto &warm : m_warmFutures) {
        waitUntil(warm, deadline);
    }
    disconnect(&m_prepareWatcher, nullptr, this, nullptr);
    disconnect(&m_countWatcher, nullptr, this, nullptr);
}

void OriginalAnalysisController::onStickRemoved(const QString &libraryId)
{
    // Its warms stop; one that finishes all the same is not kept
    // (forgetKeptAnalysisNames() and forgetKeptRecordsUnder() see to it).
    if (const auto cancel = m_warmCancels.find(libraryId); cancel != m_warmCancels.end()) {
        cancel->second.cancel();
        m_warmCancels.erase(cancel);
    }
    if (m_counting.stickId == libraryId.toStdString()) {
        m_countCancel.cancel();
    }
    if (m_countNext && m_countNext->stickId == libraryId.toStdString()) {
        m_countNext.reset();
    }
    forgetKeptAnalysisNames(libraryId.toStdString());
    // By its root too, which the names may not know (never listed).
    if (const auto paths = m_warmPaths.find(libraryId); paths != m_warmPaths.end()) {
        const QString any = paths->second.first.isEmpty() ? paths->second.second : paths->second.first;
        if (!any.isEmpty()) {
            forgetKeptRecordsUnder(pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(any.toStdString())));
        }
    }
    m_warmPaths.erase(libraryId);
    std::erase_if(m_stickIds, [&](const auto &known) { return known.second == libraryId; });
}

void OriginalAnalysisController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
}

void OriginalAnalysisController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

void OriginalAnalysisController::refuse(const QString &message)
{
    setErrorMessage(message);
    emit restoreRefused(message);
}

bool OriginalAnalysisController::attachSession(const QString &rekordboxPath, const QString &enginePath)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session =
        registry->sessionFor(registry->libraryIdForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath));
    if (!session) {
        refuse(QStringLiteral("This stick cannot be edited."));
        return false;
    }
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        m_staged.clear();
        m_session = session;
        connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
            const auto before = m_staged.size();
            std::erase_if(m_staged, [&](const auto &change) { return change->id() == changeId; });
            if (m_staged.size() != before) {
                emit stagedChanged();
                emit cueReviewChanged();
            }
        });
        connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
            m_staged.clear();
            emit stagedChanged();
            emit cueReviewChanged();
        });
        connect(m_session, &LibraryEditSession::pendingChanged, this, &OriginalAnalysisController::prune);
    }
    return true;
}

void OriginalAnalysisController::prune()
{
    if (!m_session || m_session->writing()) {
        return;
    }
    const auto before = m_staged.size();
    std::erase_if(m_staged, [this](const auto &change) { return !m_session->hasChange(change->id()); });
    if (m_staged.size() != before) {
        emit stagedChanged();
        emit cueReviewChanged();
    }
}

void OriginalAnalysisController::refreshKeptCount(const QString &rekordboxPath, const QString &enginePath,
                                                  const QString &playlist, const QStringList &titles)
{
    AnalysisRestoreRequest request;
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    request.playlist = playlist.toStdString();
    request.playlistTitles = titlesOf(titles);
    request.stickId = stickIdFor(rekordboxPath, enginePath).toStdString();
    if (m_countWatcher.future().isValid() && !m_countWatcher.future().isFinished()) {
        // One at a time: the newest question is asked when this one lands.
        m_countNext = request;
        return;
    }
    m_countingPlaylist = playlist;
    m_counting = request;
    m_countCancel = application::CancellationToken();
    m_countWatcher.setFuture(runRead([request, cancel = m_countCancel]() { return countKeptOriginals(request, cancel); }));
}

QString OriginalAnalysisController::stickIdFor(const QString &rekordboxPath, const QString &enginePath) const
{
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    if (any.isEmpty()) {
        return {};
    }
    if (const auto known = m_stickIds.find(any); known != m_stickIds.end()) {
        return known->second;
    }
    const QString id = EditSessionRegistry::instance()->libraryIdForPath(any);
    m_stickIds[any] = id;
    return id;
}

void OriginalAnalysisController::warmKeptCounts(const QString &rekordboxPath, const QString &enginePath)
{
    AnalysisRestoreRequest request;
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    request.stickId = stickIdFor(rekordboxPath, enginePath).toStdString();
    if (request.stickId.empty()) {
        return;
    }
    m_warmPaths[QString::fromStdString(request.stickId)] = {rekordboxPath, enginePath};
    std::erase_if(m_warmFutures, [](const QFuture<bool> &f) { return f.isFinished(); });
    const QString id = QString::fromStdString(request.stickId);
    auto token = m_warmCancels.find(id);
    if (token == m_warmCancels.end()) {
        token = m_warmCancels.emplace(id, application::CancellationToken()).first;
    } else if (token->second.cancelled()) {
        // Stopped by a save on the stick (#229): this warm starts afresh.
        token->second = application::CancellationToken();
    }
    // A prefetch: Browse warms the counts on its own, so a save, an undo
    // or a restore of the stick stops it and has it run again once it is
    // over, and while one runs it does not start (#229). The rerun comes
    // on the thread the task ends on, so it is posted here.
    const std::string catalog = (rekordboxPath.isEmpty() ? enginePath : rekordboxPath).toStdString();
    auto ticket = std::make_shared<application::PrefetchRegistry::Ticket>(application::PrefetchRegistry::instance().begin(
        catalog, token->second, this, "kept-counts\n" + request.stickId, [this, rekordboxPath, enginePath] {
            QMetaObject::invokeMethod(
                this, [this, rekordboxPath, enginePath] { warmKeptCounts(rekordboxPath, enginePath); },
                Qt::QueuedConnection);
        }));
    if (!ticket->admitted()) {
        return;
    }
    m_warmFutures.push_back(runRead([request, cancel = token->second, ticket]() {
        ticket->workingHere();
        try {
            seabass::gui::warmKeptCounts(request, cancel);
            return true;
        } catch (const std::exception &) {
            // A stick that cannot be read leaves the counts unknown: the
            // menu asks again when it opens.
            return false;
        }
    }));
}

int OriginalAnalysisController::cachedKeptCount(const QString &rekordboxPath, const QString &enginePath,
                                                const QString &playlist, const QStringList &titles) const
{
    const QString id = stickIdFor(rekordboxPath, enginePath);
    return id.isEmpty() ? -1 : keptCountFromCache(id.toStdString(),
                                           keptPlaylistKey(playlist.toStdString(), titlesOf(titles)));
}

void OriginalAnalysisController::onCounted()
{
    QString thrown;
    const int count = takeResult(m_countWatcher, &thrown);
    if (m_countNext) {
        const AnalysisRestoreRequest next = *m_countNext;
        m_countNext.reset();
        refreshKeptCount(next.rekordboxPath, next.enginePath, QString::fromStdString(next.playlist),
                         listOf(next.playlistTitles));
        return;
    }
    m_keptCount = thrown.isEmpty() ? count : -1;
    m_keptCountPlaylist = m_countingPlaylist;
    emit keptCountChanged();
}

QString OriginalAnalysisController::cachedKeptWhose(const QString &rekordboxPath, const QString &enginePath,
                                                   const QString &playlist, const QStringList &titles) const
{
    const QString id = stickIdFor(rekordboxPath, enginePath);
    if (id.isEmpty()) {
        return {};
    }
    int withEngine = 0;
    const int count = keptCountFromCache(id.toStdString(),
                                           keptPlaylistKey(playlist.toStdString(), titlesOf(titles)), &withEngine);
    return count > 0 && withEngine == 0 ? QStringLiteral("rekordbox") : QString();
}

QString OriginalAnalysisController::keptOriginalOf(const QString &rekordboxPath, const QString &enginePath,
                                                   const QString &filePath) const
{
    // Analyse again keeps only where rekordbox's libraries are.
    if (rekordboxPath.isEmpty() || filePath.isEmpty()) {
        return {};
    }
    const QString id = stickIdFor(rekordboxPath, enginePath);
    if (id.isEmpty()) {
        return {};
    }
    const fs::path root = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(rekordboxPath.toStdString()));
    const std::string relative = application::stickRelativePathOf(filePath.toStdString(), pathToUtf8(root));
    if (relative.empty()) {
        return {};
    }
    switch (keptOriginalFromCache(id.toStdString(), root, application::normalizedPathKey(relative))) {
    case KeptOriginal::Rekordbox:
        return QStringLiteral("rekordbox");
    case KeptOriginal::RekordboxWithEngine:
        return QStringLiteral("both");
    case KeptOriginal::Unknown:
    case KeptOriginal::None:
        break;
    }
    return {};
}

bool OriginalAnalysisController::restoreOriginalAnalysis(const QString &rekordboxPath, const QString &enginePath,
                                                         const QString &playlist, const QStringList &titles)
{
    setErrorMessage({});
    if (playlist.isEmpty()) {
        refuse(QStringLiteral("Restore original analysis takes the tracks of a playlist."));
        return false;
    }
    AnalysisRestoreRequest request;
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    request.playlist = playlist.toStdString();
    request.playlistTitles = titlesOf(titles);
    return startRestore(std::move(request), playlist, {});
}

bool OriginalAnalysisController::restoreOriginalAnalysisOfTrack(const QString &rekordboxPath,
                                                                const QString &enginePath, const QString &filePath)
{
    setErrorMessage({});
    if (filePath.isEmpty()) {
        refuse(QStringLiteral("Restore original analysis takes a track's file."));
        return false;
    }
    AnalysisRestoreRequest request;
    request.rekordboxPath = rekordboxPath;
    request.enginePath = enginePath;
    request.filePath = filePath.toStdString();
    // Named before the request is moved: the order a call's arguments are
    // evaluated in is the compiler's, and clang moves the request first
    // (#227).
    const QString track = pathToQString(pathFromUtf8(request.filePath).filename());
    return startRestore(std::move(request), {}, track);
}

bool OriginalAnalysisController::startRestore(AnalysisRestoreRequest request, const QString &playlist,
                                              const QString &track)
{
    if (m_busy) {
        refuse(QStringLiteral("The original analysis is being looked up already."));
        return false;
    }
    if (!attachSession(request.rekordboxPath, request.enginePath)) {
        return false;
    }
    if (m_session->writing()) {
        refuse(m_session->writeRefusalText());
        return false;
    }
    request.cueFollowThresholdMs = storedCueFollowThresholdMs(openSeabassSettings());
    m_request = request;
    m_preparingPlaylist = playlist;
    m_preparingTrack = track;
    m_cancel = application::CancellationToken();
    // A restore that is refused takes back nothing of the one before.
    m_lastStagedIds.clear();
    setBusy(true);
    m_prepareWatcher.setFuture(
        runRead([request, cancel = m_cancel]() { return prepareAnalysisRestore(request, cancel); }));
    return true;
}

void OriginalAnalysisController::onPrepared()
{
    QString thrown;
    PreparedAnalysisRestore prepared = takeResult(m_prepareWatcher, &thrown);
    const QString playlist = m_preparingPlaylist;
    const QString track = m_preparingTrack;
    m_preparingPlaylist.clear();
    m_preparingTrack.clear();
    setBusy(false);
    if (m_cancel.cancelled()) {
        return;
    }
    if (!thrown.isEmpty()) {
        refuse(QStringLiteral("The original analysis could not be looked up: %1").arg(thrown));
        return;
    }
    if (!prepared.refusal.empty()) {
        refuse(QString::fromStdString(prepared.refusal));
        return;
    }
    if (!attachSession(m_request.rekordboxPath, m_request.enginePath)) {
        return;
    }
    // A track whose Analyse again waits to be saved keeps waiting: the two
    // would write over each other in one save.
    // A track whose restore waits already (an earlier one, accepted) is
    // left as it was staged, its cue switch as chosen: staged again it
    // would be replaced, and this dialog's Take back would take it away.
    std::vector<std::shared_ptr<RestoreAnalysisChange>> changes;
    int alreadyStaged = 0;
    const QStringList waiting = m_session->pendingIds();
    const std::string root = m_session->stickRoot().toStdString();
    for (auto &change : prepared.changes) {
        if (!analysisStagedAs(waiting, ReanalyseTrackChange::idFor(change->stickPath()), change->stickPath(), root).isEmpty()) {
            prepared.leftAlone.push_back({change->audioFile(), "Analyse again of it waits to be saved: save it or take "
                                                               "it back first"});
        } else if (!analysisStagedAs(waiting, change->id(), change->stickPath(), root).isEmpty()) {
            ++alreadyStaged;
        } else {
            changes.push_back(change);
        }
    }
    if (!changes.empty()) {
        std::vector<std::shared_ptr<PendingChange>> pending(changes.begin(), changes.end());
        if (m_session->writing()) {
            // A save started while the restores were read: said here, once.
            refuse(m_session->writeRefusalText());
            return;
        }
        if (!m_session->stageAll(std::move(pending), false)) {
            refuse(QStringLiteral("The restores could not be staged on this stick."));
            return;
        }
        m_staged.insert(m_staged.end(), changes.begin(), changes.end());
        emit stagedChanged();
    }
    // The dialog's review and Take back are this restore's: an earlier one
    // stays staged as it was.
    m_lastStagedIds.clear();
    for (const auto &change : changes) {
        m_lastStagedIds.insert(change->id());
    }
    int cueTracks = 0;
    int cuesToMove = 0;
    int autoTracks = 0;
    int blockedTracks = 0;
    int unknownOrigin = 0;
    int cannotMove = 0;
    int overCues = 0;
    for (const auto &change : changes) {
        unknownOrigin += change->cueReview().originUnknown ? 1 : 0;
        overCues += !change->cueSwitchShown() && change->cueReview().overCues.over != application::GridOverCues::GoesIn
                        ? 1
                        : 0;
        if (!change->cueReview().cuesCannotMove.empty()) {
            ++cannotMove;
            continue;
        }
        const int moves = static_cast<int>(change->cueReview().plan.moves.size());
        cueTracks += moves > 0 ? 1 : 0;
        cuesToMove += moves;
        autoTracks += moves > 0 && change->movesOnTheirOwnUnderMs() > 0 ? 1 : 0;
        blockedTracks += change->cueReview().blocked > 0 ? 1 : 0;
    }
    QVariantList leftAlone;
    for (const LeftOut &left : prepared.leftAlone) {
        leftAlone << QVariantMap{{QStringLiteral("name"), pathToQString(pathFromUtf8(left.sourceFile).filename())},
                                 {QStringLiteral("why"), QString::fromStdString(left.why)}};
    }
    m_lastRestore = QVariantMap{
        {QStringLiteral("playlist"), playlist},
        {QStringLiteral("track"), track},
        {QStringLiteral("staged"), static_cast<int>(changes.size())},
        {QStringLiteral("alreadyStaged"), alreadyStaged},
        {QStringLiteral("tracks"), prepared.tracks},
        {QStringLiteral("leftAlone"), leftAlone},
        {QStringLiteral("cueTracks"), cueTracks},
        {QStringLiteral("cuesToMove"), cuesToMove},
        {QStringLiteral("autoCueTracks"), autoTracks},
        {QStringLiteral("askedCueTracks"), cueTracks - autoTracks},
        {QStringLiteral("cueFollowThresholdMs"), m_request.cueFollowThresholdMs},
        {QStringLiteral("blockedCueTracks"), blockedTracks},
        {QStringLiteral("unknownOriginTracks"), unknownOrigin},
        {QStringLiteral("cuesCannotMoveTracks"), cannotMove},
        {QStringLiteral("gridOverCuesTracks"), overCues},
    };
    emit cueReviewChanged();
    emit restoreReady();
}

bool OriginalAnalysisController::isOfLastRestore(const RestoreAnalysisChange &change) const
{
    return m_lastStagedIds.contains(change.id());
}

QVariantList OriginalAnalysisController::cueReview() const
{
    QVariantList rows;
    for (const auto &change : m_staged) {
        if (!isOfLastRestore(*change)) {
            continue;
        }
        const auto &plan = change->cueReview().plan;
        if (plan.moves.empty()) {
            continue;
        }
        rows << QVariantMap{{QStringLiteral("changeId"), change->id()},
                            {QStringLiteral("subject"), change->subject()},
                            {QStringLiteral("moves"), static_cast<int>(plan.moves.size())},
                            {QStringLiteral("largestMoveMs"), static_cast<int>(application::largestCueMoveMs(plan))},
                            {QStringLiteral("moveCues"), change->moveCues()},
                            {QStringLiteral("chosen"), change->moveCuesChosen()},
                            {QStringLiteral("cannotMove"), QString::fromStdString(change->cueReview().cuesCannotMove)}};
    }
    return rows;
}

QVariantList OriginalAnalysisController::gridOverCuesReview() const
{
    QVariantList rows;
    for (const auto &change : m_staged) {
        const auto &over = change->cueReview().overCues;
        if (!isOfLastRestore(*change) || change->cueSwitchShown() || over.over == application::GridOverCues::GoesIn) {
            continue;
        }
        rows << QVariantMap{{QStringLiteral("changeId"), change->id()},
                            {QStringLiteral("subject"), change->subject()},
                            {QStringLiteral("offBeat"),
                             over.over == application::GridOverCues::OffTheBeat ? over.cuesOffBeat : 0},
                            {QStringLiteral("anyway"), change->restoreGridAnyway()}};
    }
    return rows;
}

bool OriginalAnalysisController::setRestoreGridAnyway(const QString &changeId, bool anyway)
{
    if (m_session && m_session->writing()) {
        return false;
    }
    for (const auto &change : m_staged) {
        if (change->id() == changeId && isOfLastRestore(*change) && !change->cueSwitchShown()) {
            change->setRestoreGridAnyway(anyway);
        }
    }
    emit cueReviewChanged();
    return true;
}

bool OriginalAnalysisController::setMoveCuesBack(const QString &changeId, bool move)
{
    if (m_session && m_session->writing()) {
        return false;
    }
    for (const auto &change : m_staged) {
        // A track whose cue points cannot go back keeps its switch off.
        if (change->id() == changeId && change->cueReview().cuesCannotMove.empty()) {
            change->setMoveCues(move);
        }
    }
    emit cueReviewChanged();
    return true;
}

bool OriginalAnalysisController::setMoveCuesBackForAll(bool move)
{
    if (m_session && m_session->writing()) {
        return false;
    }
    for (const auto &change : m_staged) {
        if (isOfLastRestore(*change) && !change->cueReview().plan.moves.empty()
            && change->cueReview().cuesCannotMove.empty()) {
            change->setMoveCues(move);
        }
    }
    emit cueReviewChanged();
    return true;
}

void OriginalAnalysisController::dropStaged()
{
    if (!m_session || m_session->writing()) {
        return;
    }
    QStringList ids;
    for (const auto &change : m_staged) {
        if (isOfLastRestore(*change)) {
            ids << change->id();
        }
    }
    if (ids.isEmpty()) {
        return;
    }
    m_session->unstageAll(ids);
    std::erase_if(m_staged, [this](const auto &change) { return isOfLastRestore(*change); });
    m_lastStagedIds.clear();
    emit stagedChanged();
    emit cueReviewChanged();
}

// Free Up Space.

std::uint64_t KeptAnalysisSpaceController::Group::bytes() const
{
    std::uint64_t sum = 0;
    for (const auto &file : files) {
        sum += file.bytes;
    }
    return sum;
}

KeptAnalysisSpaceController::KeptAnalysisSpaceController(QObject *parent) : QObject(parent)
{
    connect(&m_listWatcher, &QFutureWatcher<Listing>::finished, this, &KeptAnalysisSpaceController::onListed);
}

KeptAnalysisSpaceController::~KeptAnalysisSpaceController()
{
    waitBriefly(m_listWatcher);
    disconnect(&m_listWatcher, nullptr, this, nullptr);
}

KeptAnalysisSpaceController::Listing KeptAnalysisSpaceController::listKept(const std::string &stickRoot,
                                                                           const std::string &enginePath)
{
    Listing listing;
    const fs::path root = pathFromUtf8(stickRoot);
    const fs::path engineLibrary = enginePath.empty() ? root / "Engine Library" : pathFromUtf8(enginePath);
    Group rekordbox{QStringLiteral("rekordbox"), false, {}, false};
    Group engine{QStringLiteral("engine"), false, {}, false};
    // Unticked like the others: deleting is always the person's choice,
    // and a track not on the stick under its name may have been moved or
    // renamed outside Seabass.
    Group rekordboxGone{QStringLiteral("rekordbox"), true, {}, false};
    Group engineGone{QStringLiteral("engine"), true, {}, false};
    // Kept where the analysis ledger had been lost: the analysis that was
    // on the stick before, whoever made it.
    Group earlier{QStringLiteral("earlier"), false, {}, false};
    Group earlierGone{QStringLiteral("earlier"), true, {}, false};
    Group rekordboxDamaged{QStringLiteral("rekordbox"), false, {}, false, true};
    Group engineDamaged{QStringLiteral("engine"), false, {}, false, true};
    std::string error;
    // The kept files of one track share their name's stem (both are the
    // hash of its key).
    const auto stemOf = [](const std::string &file) {
        const std::string name = pathToUtf8(pathFromUtf8(file).filename());
        return name.substr(0, name.find('.'));
    };
    std::set<std::string> analysedAgain;
    // Entries of which the track cannot be told: in no group, so never removed.
    int unchecked = 0;
    std::string firstUnchecked;
    infrastructure::paths::FolderNames folders;
    // The group of one entry, or none when its track cannot be told.
    const auto goneOrNot = [&](const QString &kind, const infrastructure::local::KeptAnalysisFileInfo &info)
        -> std::optional<bool> {
        std::string why;
        const infrastructure::Presence track = keptAnalysisTrack(kind, info, root, engineLibrary, folders, &why);
        if (track == infrastructure::Presence::CannotTell) {
            if (unchecked++ == 0) {
                firstUnchecked = why;
            }
            return std::nullopt;
        }
        return track == infrastructure::Presence::NotThere;
    };
    for (auto &info : infrastructure::local::listKeptRekordboxAnalyses(root, &error)) {
        analysedAgain.insert(stemOf(info.file));
        if (info.damaged) {
            rekordboxDamaged.files.push_back(std::move(info));
            continue;
        }
        const std::optional<bool> known = goneOrNot(QStringLiteral("rekordbox"), info);
        if (!known) {
            continue;
        }
        const bool gone = *known;
        (info.originKnown ? (gone ? rekordboxGone : rekordbox) : (gone ? earlierGone : earlier))
            .files.push_back(std::move(info));
    }
    // The player's analysis only of tracks Analyse again kept rekordbox's
    // of. One that Beat Grids & Waveforms kept alone is that page's, with
    // its own way back (Restore Engine's Analysis), and is not listed:
    // Free Up Space never offered to remove those.
    // Filtered by name before any is opened: nothing kept of rekordbox's,
    // nothing of the player's is read.
    std::string engineError;
    const auto ofAnalysedAgain = [&](const fs::path &file) {
        return analysedAgain.count(stemOf(pathToUtf8(file))) > 0;
    };
    for (auto &info : analysedAgain.empty() ? std::vector<infrastructure::local::KeptAnalysisFileInfo>{}
                                            : infrastructure::local::listKeptEngineAnalyses(root, &engineError,
                                                                                            ofAnalysedAgain)) {
        if (info.damaged) {
            engineDamaged.files.push_back(std::move(info));
        } else if (const std::optional<bool> gone = goneOrNot(QStringLiteral("engine"), info)) {
            (*gone ? engineGone : engine).files.push_back(std::move(info));
        }
    }
    if (unchecked == 1) {
        listing.unchecked = QStringLiteral("One kept original analysis is not offered for removal: whether its track "
                                           "is on the stick cannot be told (%1). Check the stick, then open Free Up "
                                           "Space again.")
                                .arg(QString::fromStdString(firstUnchecked));
    } else if (unchecked > 1) {
        listing.unchecked = QStringLiteral("%1 kept original analyses are not offered for removal: whether their "
                                           "tracks are on the stick cannot be told (the first: %2). Check the stick, "
                                           "then open Free Up Space again.")
                                .arg(unchecked)
                                .arg(QString::fromStdString(firstUnchecked));
    }
    const std::string both = error.empty() ? engineError : engineError.empty() ? error : error + "; " + engineError;
    listing.error = QString::fromStdString(both);
    for (Group *group : {&rekordbox, &earlier, &engine, &rekordboxGone, &earlierGone, &engineGone,
                         &rekordboxDamaged, &engineDamaged}) {
        if (!group->files.empty()) {
            listing.groups.push_back(std::move(*group));
        }
    }
    return listing;
}

bool KeptAnalysisSpaceController::neededByStagedChange(const infrastructure::local::KeptAnalysisFileInfo &file) const
{
    return m_session
           && (m_session->stagedChangeNeeds(QString::fromStdString(file.file))
               || (!file.record.empty() && m_session->stagedChangeNeeds(QString::fromStdString(file.record))));
}

int KeptAnalysisSpaceController::neededIn(const Group &group) const
{
    return static_cast<int>(std::count_if(group.files.begin(), group.files.end(),
                                          [this](const auto &file) { return neededByStagedChange(file); }));
}

std::uint64_t KeptAnalysisSpaceController::removableBytes(const Group &group) const
{
    std::uint64_t sum = 0;
    for (const auto &file : group.files) {
        sum += neededByStagedChange(file) ? 0 : file.bytes;
    }
    return sum;
}

QVariantList KeptAnalysisSpaceController::groups() const
{
    QVariantList rows;
    for (const Group &group : m_groups) {
        rows << QVariantMap{{QStringLiteral("kind"), group.kind},
                            {QStringLiteral("gone"), group.gone},
                            {QStringLiteral("count"), static_cast<int>(group.files.size())},
                            {QStringLiteral("bytes"), static_cast<qlonglong>(group.bytes())},
                            {QStringLiteral("sizeHuman"), humanSize(group.bytes())},
                            {QStringLiteral("included"), group.included},
                            {QStringLiteral("damaged"), group.damaged},
                            // Of `count`, the files a change staged on another
                            // page needs, which stay (#471).
                            {QStringLiteral("needed"), neededIn(group)}};
    }
    return rows;
}

int KeptAnalysisSpaceController::totalCount() const
{
    int n = 0;
    for (const Group &group : m_groups) {
        n += static_cast<int>(group.files.size());
    }
    return n;
}

QString KeptAnalysisSpaceController::totalBytesHuman() const
{
    std::uint64_t sum = 0;
    for (const Group &group : m_groups) {
        sum += group.bytes();
    }
    return humanSize(sum);
}

int KeptAnalysisSpaceController::includedCount() const
{
    int n = 0;
    for (const Group &group : m_groups) {
        // Not the ones a staged change needs: they stay (#471).
        n += group.included ? static_cast<int>(group.files.size()) - neededIn(group) : 0;
    }
    return n;
}

QString KeptAnalysisSpaceController::includedBytesHuman() const
{
    return humanSize(static_cast<std::uint64_t>(includedBytes()));
}

qlonglong KeptAnalysisSpaceController::includedBytes() const
{
    std::uint64_t sum = 0;
    for (const Group &group : m_groups) {
        sum += group.included ? removableBytes(group) : 0;
    }
    return static_cast<qlonglong>(sum);
}

void KeptAnalysisSpaceController::refresh(const QString &rekordboxPath, const QString &enginePath)
{
    if (busy()) {
        return;
    }
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    // The stick this listing is of: a removal writes only to that one
    // (#383), not to another stick put in its place since.
    m_strongIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(
        EditSessionRegistry::instance()->mountPointForPath(lockPath()));
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    if (any.isEmpty()) {
        return;
    }
    m_listing = true;
    emit busyChanged();
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(any.toStdString());
    m_listWatcher.setFuture(runRead([stickRoot, engine = enginePath.toStdString()]() { return listKept(stickRoot, engine); }));
}

void KeptAnalysisSpaceController::onListed()
{
    QString thrown;
    Listing listing = takeResult(m_listWatcher, &thrown);
    m_listing = false;
    m_groups = std::move(listing.groups);
    m_error = thrown.isEmpty() ? listing.error : thrown;
    m_uncheckedNote = listing.unchecked;
    attachSession();
    syncTicksFromSession();
    emit busyChanged();
    emit groupsChanged();
}

void KeptAnalysisSpaceController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString path = lockPath();
    LibraryEditSession *session = path.isEmpty() ? nullptr : registry->sessionFor(registry->libraryIdForPath(path));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
    }
    m_session = session;
    if (!m_session) {
        return;
    }
    if (m_enginePath.isEmpty()) {
        m_session->setLibraryPaths(m_rekordboxPath, QString());
    } else {
        m_session->setLibraryPaths(m_rekordboxPath, m_enginePath);
    }
    connect(m_session, &LibraryEditSession::pendingChanged, this, [this]() {
        syncTicksFromSession();
        emit groupsChanged();
    });
    connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
        // What was removed is gone, and what was left alone is listed again.
        if (summary.value(QStringLiteral("owner")).toString() == FreeUpSpaceOwner
            || summary.value(QStringLiteral("undo")).toBool()) {
            refresh(m_rekordboxPath, m_enginePath);
        }
    });
}

void KeptAnalysisSpaceController::syncTicksFromSession()
{
    std::set<std::string> staged;
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            if (const auto *kept = dynamic_cast<const RemoveKeptAnalysisChange *>(change.get())) {
                for (const auto &entry : kept->entries()) {
                    staged.insert(entry.info.file);
                }
            }
        }
    }
    for (Group &group : m_groups) {
        group.included = std::any_of(group.files.begin(), group.files.end(),
                                     [&](const auto &file) { return staged.count(file.file) > 0; });
    }
}

bool KeptAnalysisSpaceController::restage()
{
    attachSession();
    const auto refuse = [this](const QString &message) {
        m_error = message;
        syncTicksFromSession();
        emit groupsChanged();
        return false;
    };
    if (!m_session) {
        return refuse(QStringLiteral("This stick's library could not be identified, so nothing was staged. Open the "
                                     "stick again from the stick list."));
    }
    if (m_session->writing()) {
        return refuse(m_session->writeRefusalText());
    }
    // Only for the stick this listing is of (#383), not another stick put
    // in its place since.
    if (!m_strongIdAtRead.isEmpty()) {
        auto *registry = EditSessionRegistry::instance();
        const QString there = registry->strongStickIdentityAt(registry->mountPointForPath(lockPath()));
        if (!there.isEmpty() && there != m_strongIdAtRead) {
            return refuse(QStringLiteral("The stick at this place is not the one this page read: another stick is "
                                         "there now. Nothing was staged. Go back and open the stick that is there "
                                         "from the stick list."));
        }
    }
    std::vector<KeptAnalysisToRemove> entries;
    for (const Group &group : m_groups) {
        if (!group.included) {
            continue;
        }
        for (const auto &file : group.files) {
            // One a change staged on another page needs stays (#471), and
            // its row says so (groups(): "needed").
            if (neededByStagedChange(file)) {
                continue;
            }
            entries.push_back({group.kind, group.gone, file});
        }
    }
    // The removal of unused files (#385) saves on its own, so nothing is
    // staged beside it.
    if (!entries.empty() && m_session->hasChange(RemoveUnusedFilesChange::changeId())) {
        return refuse(QStringLiteral("The removal of unused files is staged and saves on its own: save it or take "
                                     "it back first."));
    }
    m_error.clear();
    bool ok = true;
    if (entries.empty()) {
        m_session->unstage(RemoveKeptAnalysisChange::changeId());
    } else {
        ok = m_session->stage(std::make_unique<RemoveKeptAnalysisChange>(lockPath(), m_enginePath, std::move(entries)));
    }
    syncTicksFromSession();
    emit groupsChanged();
    return ok;
}

bool KeptAnalysisSpaceController::setIncluded(int index, bool included)
{
    if (busy() || index < 0 || index >= static_cast<int>(m_groups.size())) {
        return false;
    }
    m_groups[static_cast<std::size_t>(index)].included = included;
    return restage();
}

bool KeptAnalysisSpaceController::setAllIncluded(bool included)
{
    if (busy() || m_groups.empty()) {
        return false;
    }
    for (Group &group : m_groups) {
        group.included = included;
    }
    return restage();
}

QString KeptAnalysisSpaceController::lockPath() const
{
    return m_enginePath.isEmpty() ? m_rekordboxPath : m_enginePath;
}

}  // namespace seabass::gui
