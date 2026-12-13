// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "playlist_export_controller.hpp"

#include <QDate>
#include <QFile>
#include <QThread>

#include <chrono>
#include <utility>

#include "gui/async_request.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/future_result.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_import_cover.hpp"

namespace seabass::gui
{

namespace
{

// How long going away waits for a worker told to stop before letting it
// go, as the import's does.
constexpr std::chrono::milliseconds LetGoAfter{1000};

// A cover from the picture file A's library names, at the sizes an import
// writes.
std::optional<CoverPictures> readPictureFile(const std::string &pictureFile)
{
    QFile file(pathToQString(pathFromUtf8(pictureFile)));
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QByteArray bytes = file.readAll();
    if (bytes.isEmpty()) {
        return std::nullopt;
    }
    return scaleCoverPictures(bytes.toStdString());
}

QString statusName(PlaylistExportRow::Status status)
{
    switch (status) {
    case PlaylistExportRow::Status::Copy:
        return QStringLiteral("copy");
    case PlaylistExportRow::Status::OnTarget:
        return QStringLiteral("onTarget");
    case PlaylistExportRow::Status::Unsure:
        return QStringLiteral("unsure");
    case PlaylistExportRow::Status::Differs:
        return QStringLiteral("differs");
    case PlaylistExportRow::Status::LeftOut:
        break;
    }
    return QStringLiteral("leftOut");
}

QString existingName(PlaylistExportChoices::Existing existing)
{
    switch (existing) {
    case PlaylistExportChoices::Existing::AddMissing:
        return QStringLiteral("add");
    case PlaylistExportChoices::Existing::NewName:
        return QStringLiteral("rename");
    case PlaylistExportChoices::Existing::Ask:
        break;
    }
    return QStringLiteral("ask");
}

}  // namespace

PlaylistExportController::PlaylistExportController(QObject *parent)
    : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<PreparedPlaylistExport>::finished, this, &PlaylistExportController::onPrepared);
}

PlaylistExportController::~PlaylistExportController()
{
    // As the import's controller: the worker is told to stop and waited
    // for a moment, then let go. It writes nothing and holds its own
    // copies of the request and the token.
    m_cancel.cancel();
    const auto deadline = std::chrono::steady_clock::now()
                          + (AsyncWorkers::instance().shuttingDown() ? std::chrono::milliseconds(0) : LetGoAfter);
    while (m_watcher.future().isValid() && !m_watcher.future().isFinished()
           && std::chrono::steady_clock::now() < deadline) {
        QThread::msleep(5);
    }
    disconnect(&m_watcher, nullptr, this, nullptr);
}

bool PlaylistExportController::prepare(const QString &sourceRekordbox, const QString &sourceEngine,
                                       const QString &targetRekordbox, const QString &targetEngine,
                                       const QString &playlist)
{
    setErrorMessage({});
    if (m_busy) {
        setErrorMessage(tr("The export is being prepared already."));
        return false;
    }
    if (playlist.isEmpty()) {
        setErrorMessage(tr("No playlist to export."));
        return false;
    }
    if ((sourceRekordbox.isEmpty() && sourceEngine.isEmpty()) || (targetRekordbox.isEmpty() && targetEngine.isEmpty())) {
        setErrorMessage(tr("Both sticks are needed to export a playlist."));
        return false;
    }
    const bool sameTarget = targetRekordbox == m_request.targetRekordboxPath && targetEngine == m_request.targetEnginePath;
    if (!sameTarget && !m_staged.empty()) {
        dropStaged();
    }
    m_request = PlaylistExportRequest{};
    m_request.sourceRekordboxPath = sourceRekordbox;
    m_request.sourceEnginePath = sourceEngine;
    m_request.targetRekordboxPath = targetRekordbox;
    m_request.targetEnginePath = targetEngine;
    m_request.playlist = playlist.toStdString();
    m_overview.clear();
    emit overviewChanged();
    return start();
}

bool PlaylistExportController::setExistingPlaylist(const QString &choice, const QString &newName)
{
    if (choice == QLatin1String("add")) {
        m_request.choices.existing = PlaylistExportChoices::Existing::AddMissing;
    } else if (choice == QLatin1String("rename")) {
        m_request.choices.existing = PlaylistExportChoices::Existing::NewName;
        m_request.choices.newName = newName.trimmed().toStdString();
    } else {
        m_request.choices.existing = PlaylistExportChoices::Existing::Ask;
    }
    return refresh();
}

bool PlaylistExportController::setUnsureChoice(const QString &sourceFile, const QString &choice)
{
    if (choice == QLatin1String("ask")) {
        m_request.choices.unsure.erase(sourceFile.toStdString());
    } else {
        m_request.choices.unsure[sourceFile.toStdString()] = choice.toStdString();
    }
    return refresh();
}

bool PlaylistExportController::setDifferingChoice(const QString &sourceFile, const QString &choice)
{
    if (choice == QLatin1String("keep") || choice == QLatin1String("leave")) {
        m_request.choices.differing[sourceFile.toStdString()] = choice == QLatin1String("keep");
    } else {
        m_request.choices.differing.erase(sourceFile.toStdString());
    }
    return refresh();
}

bool PlaylistExportController::setAllDiffering(const QString &choice)
{
    for (const QVariant &value : m_overview.value(QStringLiteral("rows")).toList()) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("status")).toString() != QLatin1String("differs")) {
            continue;
        }
        const std::string file = row.value(QStringLiteral("sourceFile")).toString().toStdString();
        if (choice == QLatin1String("keep") || choice == QLatin1String("leave")) {
            m_request.choices.differing[file] = choice == QLatin1String("keep");
        } else {
            m_request.choices.differing.erase(file);
        }
    }
    return refresh();
}

bool PlaylistExportController::refresh()
{
    setErrorMessage({});
    if (m_request.playlist.empty()) {
        setErrorMessage(tr("No playlist to export."));
        return false;
    }
    if (m_busy) {
        // The answer is kept; the run in hand is stopped and started
        // again with it.
        m_cancel.cancel();
        m_watcher.waitForFinished();
    }
    return start();
}

bool PlaylistExportController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString &rekordbox = m_request.targetRekordboxPath;
    const QString &engine = m_request.targetEnginePath;
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(rekordbox.isEmpty() ? engine : rekordbox));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        forgetStaged();
        m_session = session;
        if (m_session) {
            connect(m_session, &LibraryEditSession::stateChanged, this, [this]() {
                // What was read may be half of a save: nothing is staged
                // from it.
                if (m_busy && m_session && m_session->writing()) {
                    m_saveMetRead = true;
                    m_cancel.cancel();
                }
            });
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                if (m_staged.erase(changeId) > 0) {
                    ++m_applied;
                }
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
                const bool wrote = m_applied > 0 && summary.value(QStringLiteral("written")).toInt() > 0;
                m_applied = 0;
                emit overviewChanged();
                if (wrote) {
                    emit exported();
                }
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                forgetStaged();
                emit overviewChanged();
            });
        }
    }
    if (!m_session) {
        setErrorMessage(tr("The other stick has no edit session open."));
        return false;
    }
    m_session->setLibraryPaths(rekordbox, engine);
    if (m_session->writing()) {
        setErrorMessage(tr("A save is writing to the other stick. Try again when it has finished."));
        return false;
    }
    return true;
}

bool PlaylistExportController::start()
{
    if (!attachSession()) {
        return false;
    }
    if (m_session->pendingCount() > static_cast<int>(m_staged.size())) {
        setErrorMessage(tr("The other stick has edits waiting to be saved. Save or discard them first: the export "
                           "is checked against the stick as it is."));
        return false;
    }
    m_request.date = QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")).toStdString();
    m_request.coverReader = readCoverPictures;
    m_request.pictureReader = readPictureFile;
    m_cancel = application::CancellationToken();
    m_saveMetRead = false;
    setBusy(true);
    m_watcher.setFuture(
        runRead([request = m_request, cancel = m_cancel]() { return preparePlaylistExport(request, cancel); }));
    return true;
}

void PlaylistExportController::onPrepared()
{
    QString thrown;
    PreparedPlaylistExport prepared = takeResult(m_watcher, &thrown);
    const bool cancelled = m_cancel.cancelled();
    setBusy(false);
    if (m_saveMetRead) {
        m_saveMetRead = false;
        setErrorMessage(tr("A save began on the other stick while it was read. Prepare the export again."));
        return;
    }
    if (cancelled) {
        return;
    }
    if (!thrown.isEmpty()) {
        setErrorMessage(thrown);
        return;
    }

    // The batch that waits makes way for the new one.
    if (m_session && !m_staged.empty()) {
        QStringList ids;
        for (const QString &id : m_staged) {
            ids << id;
        }
        m_session->unstageAll(ids);
    }
    m_staged.clear();
    if (prepared.staged && m_session) {
        std::vector<std::shared_ptr<PendingChange>> changes = prepared.staging.changes;
        QStringList ids;
        for (const auto &change : changes) {
            ids << change->id();
        }
        if (m_session->stageAll(std::move(changes))) {
            m_staged.insert(ids.begin(), ids.end());
        } else {
            prepared.staged = false;
            setErrorMessage(tr("The other stick's changes could not be staged: another page is editing it, or "
                               "it could not be locked for writing."));
        }
    }

    QVariantMap overview;
    overview[QStringLiteral("ready")] = true;
    overview[QStringLiteral("refusal")] = QString::fromStdString(prepared.refusal);
    overview[QStringLiteral("playlist")] = QString::fromStdString(m_request.playlist);
    overview[QStringLiteral("targetPlaylist")] = QString::fromStdString(prepared.targetPlaylist);
    overview[QStringLiteral("playlistExists")] = prepared.playlistExists;
    overview[QStringLiteral("existingChoice")] = existingName(m_request.choices.existing);
    overview[QStringLiteral("newName")] = QString::fromStdString(m_request.choices.newName);
    overview[QStringLiteral("toCopy")] = prepared.toCopy;
    overview[QStringLiteral("onTarget")] = prepared.onTarget;
    overview[QStringLiteral("unsure")] = prepared.unsure;
    overview[QStringLiteral("differing")] = prepared.differing;
    overview[QStringLiteral("leftOut")] = prepared.leftOut;
    overview[QStringLiteral("bytesToCopy")] = static_cast<double>(prepared.bytesToCopy);
    overview[QStringLiteral("freeBytes")] = static_cast<double>(prepared.freeBytes);
    overview[QStringLiteral("fits")] = prepared.fits;
    overview[QStringLiteral("openQuestions")] = prepared.openQuestions;
    overview[QStringLiteral("staged")] = prepared.staged;
    overview[QStringLiteral("note")] = QString::fromStdString(prepared.staging.note);
    QVariantList rows;
    for (const PlaylistExportRow &row : prepared.rows) {
        QVariantList candidates;
        for (const auto &[file, reason] : row.candidates) {
            candidates << QVariantMap{{QStringLiteral("file"), QString::fromStdString(file)},
                                      {QStringLiteral("reason"), QString::fromStdString(reason)}};
        }
        rows << QVariantMap{
            {QStringLiteral("sourceFile"), QString::fromStdString(row.sourceFile)},
            {QStringLiteral("title"), QString::fromStdString(row.title)},
            {QStringLiteral("artist"), QString::fromStdString(row.artist)},
            {QStringLiteral("status"), statusName(row.status)},
            {QStringLiteral("reason"), QString::fromStdString(row.reason)},
            {QStringLiteral("targetFile"), QString::fromStdString(row.targetFile)},
            {QStringLiteral("bytes"), static_cast<double>(row.bytes)},
            {QStringLiteral("choice"), QString::fromStdString(row.choice)},
            {QStringLiteral("answered"), row.answered},
            {QStringLiteral("sourceCueCount"), row.sourceCueCount},
            {QStringLiteral("targetCueCount"), row.targetCueCount},
            {QStringLiteral("sourceBpm"), row.sourceBpm},
            {QStringLiteral("targetBpm"), row.targetBpm},
            {QStringLiteral("candidates"), candidates},
        };
    }
    overview[QStringLiteral("rows")] = rows;
    m_overview = overview;
    emit overviewChanged();
}

void PlaylistExportController::cancel()
{
    m_cancel.cancel();
}

void PlaylistExportController::dropStaged()
{
    if (m_session && !m_staged.empty() && !m_session->writing()) {
        QStringList ids;
        for (const QString &id : m_staged) {
            ids << id;
        }
        m_session->unstageAll(ids);
    }
    forgetStaged();
    m_overview[QStringLiteral("staged")] = false;
    emit overviewChanged();
}

void PlaylistExportController::forgetStaged()
{
    m_staged.clear();
    m_applied = 0;
}

void PlaylistExportController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
}

void PlaylistExportController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

}  // namespace seabass::gui
