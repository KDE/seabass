// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "playlist_export_controller.hpp"

#include <QDate>
#include <QFile>

#include <algorithm>
#include <utility>

#include "gui/async_request.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_import_cover.hpp"

namespace seabass::gui
{

namespace
{

// The stick a library folder (PIONEER or Engine Library) is on.
std::function<void()> &prepareGate()
{
    static std::function<void()> gate;
    return gate;
}

QString stickRootOf(const QString &rekordbox, const QString &engine)
{
    const QString library = rekordbox.isEmpty() ? engine : rekordbox;
    return library.isEmpty() ? QString() : pathToQString(pathFromQString(library).parent_path());
}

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
}

// m_prepare tells its worker to stop and waits a bounded moment for it,
// then lets it go. The worker writes nothing and holds its own copies of
// the request and the token.
PlaylistExportController::~PlaylistExportController() = default;

void PlaylistExportController::setPrepareGateForTesting(std::function<void()> gate)
{
    prepareGate() = std::move(gate);
}

bool PlaylistExportController::prepare(const QString &sourceRekordbox, const QString &sourceEngine,
                                       const QString &targetRekordbox, const QString &targetEngine,
                                       const QString &playlist, const QString &targetLibraryId,
                                       const QString &sourceFormat)
{
    setErrorMessage({});
    if (busy()) {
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
    m_request.sourceFormat = sourceFormat.toStdString();
    m_targetLibraryId = !targetLibraryId.isEmpty() ? targetLibraryId
        : EditSessionRegistry::instance()->libraryIdForPath(targetRekordbox.isEmpty() ? targetEngine : targetRekordbox);
    m_targetStrongId.clear();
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
    // The answer is kept; a run in hand is superseded by the new one, its
    // late answer swallowed (AsyncRequest), with no wait on this thread.
    return start();
}

bool PlaylistExportController::targetIsThere()
{
    auto *registry = EditSessionRegistry::instance();
    const QString &library =
        m_request.targetRekordboxPath.isEmpty() ? m_request.targetEnginePath : m_request.targetRekordboxPath;
    const QString strongId =
        registry->strongStickIdentityAt(stickRootOf(m_request.targetRekordboxPath, m_request.targetEnginePath));
    const bool sameLibrary = registry->libraryIdForPath(library) == m_targetLibraryId;
    if (sameLibrary && (m_targetStrongId.isEmpty() || strongId.isEmpty() || strongId == m_targetStrongId)) {
        if (m_targetStrongId.isEmpty()) {
            m_targetStrongId = strongId;
        }
        return true;
    }
    setErrorMessage(tr("Another stick is now where the stick for this export was. Nothing was written to it. Go "
                       "back, plug in the right stick and export again."));
    return false;
}

bool PlaylistExportController::attachSession()
{
    // Before the session is looked up: by that place it would be the other
    // stick's, which has nothing against a save of its own.
    if (!targetIsThere()) {
        dropStaged();
        return false;
    }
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
                if (m_prepare.busy() && m_session && m_session->writing()) {
                    m_prepare.fail(tr("A save began on the other stick while it was read. Prepare the export again."));
                }
            });
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                if (m_staged.erase(changeId) > 0) {
                    ++m_applied;
                }
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
                const int written = summary.value(QStringLiteral("written")).toInt();
                const bool wrote =
                    m_applied > 0 && written + summary.value(QStringLiteral("leftAlone")).toInt() > 0;
                const bool whole = wrote && m_staged.empty() && written == summary.value(QStringLiteral("total")).toInt()
                    && summary.value(QStringLiteral("error")).toString().isEmpty();
                m_applied = 0;
                emit overviewChanged();
                if (wrote) {
                    emit exported(whole);
                }
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                forgetStaged();
                m_overview[QStringLiteral("staged")] = false;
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
        const QString doing = EditSessionRegistry::backgroundSaveDoing(m_session->runningBackgroundTag());
        setErrorMessage(doing.isEmpty()
                            ? tr("Seabass is saving changes to %1 right now. Export to it when the save is done.")
                                  .arg(m_session->stickName())
                            : tr("Seabass is %1 %2 right now. Export to it when that is done, or press Cancel on the "
                                 "bar at the bottom of the window.")
                                  .arg(doing, m_session->stickName()));
        return false;
    }
    return true;
}

bool PlaylistExportController::othersPending() const
{
    if (!m_session) {
        return false;
    }
    const auto &pending = m_session->pendingChanges();
    return std::any_of(pending.begin(), pending.end(), [this](const std::shared_ptr<PendingChange> &change) {
        const auto ours = m_staged.find(change->id());
        return ours == m_staged.end() || ours->second != change;
    });
}

QStringList PlaylistExportController::stillStaged() const
{
    QStringList ids;
    if (!m_session) {
        return ids;
    }
    for (const std::shared_ptr<PendingChange> &change : m_session->pendingChanges()) {
        const auto ours = m_staged.find(change->id());
        if (ours != m_staged.end() && ours->second == change) {
            ids << change->id();
        }
    }
    return ids;
}

bool PlaylistExportController::start()
{
    if (!attachSession()) {
        return false;
    }
    // The stick exported from, while a save writes it: what the export
    // reads now, and what its Save copies, would be its library halfway
    // written (#371). The target's Save asks again (saveRefusal).
    {
        auto *registry = EditSessionRegistry::instance();
        const QString source = m_request.sourceRekordboxPath.isEmpty() ? m_request.sourceEnginePath
                                                                       : m_request.sourceRekordboxPath;
        const QString refusal = registry->copyFromRefusal(
            registry->libraryIdForPath(source), stickRootOf(m_request.sourceRekordboxPath, m_request.sourceEnginePath));
        if (!refusal.isEmpty()) {
            setErrorMessage(refusal);
            return false;
        }
    }
    if (othersPending()) {
        // The export's own batch goes too: it shares its owner with the
        // edit, so a Save on the other page would write both together.
        dropStaged();
        setErrorMessage(tr("The other stick has edits waiting to be saved. Save or discard them first: the export "
                           "is checked against the stick as it is."));
        return false;
    }
    m_request.date = QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")).toStdString();
    m_request.sourceStick.root = stickRootOf(m_request.sourceRekordboxPath, m_request.sourceEnginePath);
    m_request.sourceStick.strongId = EditSessionRegistry::instance()->strongStickIdentityAt(m_request.sourceStick.root);
    m_request.coverReader = readCoverPictures;
    m_request.pictureReader = readPictureFile;
    // While the run reads the stick exported from, a save of it is refused
    // (#371): the staged rows would mix it before and after. Held by the
    // run's worker too, so it goes only once nothing reads that stick, on
    // any ending and after the page is gone.
    {
        auto *registry = EditSessionRegistry::instance();
        m_prepareReadMark = registry->holdLibraryReads(
            QStringList{stickRootOf(m_request.sourceRekordboxPath, m_request.sourceEnginePath)}, QString(),
            m_targetLibraryId, QString(), EditSessionRegistry::LibraryReader::ExportPrepare);
    }
    // restart, not start: an answer changed, so a run for the same pair
    // of sticks is out of date and must not serve this one.
    m_prepare.restartOnSticks(
        QString::fromStdString(m_request.playlist),
        QStringList{stickRootOf(m_request.sourceRekordboxPath, m_request.sourceEnginePath),
                    stickRootOf(m_request.targetRekordboxPath, m_request.targetEnginePath)},
        [request = m_request, readMark = m_prepareReadMark, gate = prepareGate()](application::CancellationToken cancel) {
            if (gate) {
                gate();
            }
            return preparePlaylistExport(request, cancel);
        },
        {
            [this](PreparedPlaylistExport &&prepared) {
                m_prepareReadMark.reset();
                onPrepared(std::move(prepared));
            },
            [this](const QString &message) {
                m_prepareReadMark.reset();
                setErrorMessage(message);
            },
            [this]() { m_prepareReadMark.reset(); },
        });
    return true;
}

void PlaylistExportController::onPrepared(PreparedPlaylistExport prepared)
{
    if (prepared.moment) {
        m_request.earlier = prepared.moment;
    }
    // The sticks may have changed places while the run read them.
    if (!targetIsThere()) {
        dropStaged();
        return;
    }
    // start()'s guard again, as the run lands: an edit of the other stick
    // staged while it ran (start() refused a newer run for it, and this
    // one was not stopped) must not be saved together with the export.
    if (prepared.staged && othersPending()) {
        prepared.staged = false;
        setErrorMessage(tr("The other stick has edits waiting to be saved. Save or discard them first: the export "
                           "is checked against the stick as it is."));
    }
    // The batch that waits makes way for the new one.
    if (m_session && !m_staged.empty()) {
        m_session->unstageAll(stillStaged());
    }
    m_staged.clear();
    if (prepared.staged && m_session) {
        std::vector<std::shared_ptr<PendingChange>> changes = prepared.staging.changes;
        if (m_session->stageAll(changes)) {
            for (const auto &change : changes) {
                m_staged[change->id()] = change;
            }
        } else {
            prepared.staged = false;
            setErrorMessage(tr("The other stick's changes could not be staged: another page is editing it, or "
                               "it could not be locked for writing."));
        }
    }

    QVariantMap overview;
    overview[QStringLiteral("ready")] = true;
    overview[QStringLiteral("refusal")] = QString::fromStdString(prepared.refusal);
    QStringList warnings;
    for (const std::string &warning : prepared.warnings) {
        warnings << QString::fromStdString(warning);
    }
    overview[QStringLiteral("warnings")] = warnings;
    overview[QStringLiteral("playlist")] = QString::fromStdString(m_request.playlist);
    // The playlist's own title, the last of its titles: what a new name
    // on the other stick starts from.
    overview[QStringLiteral("playlistName")] =
        prepared.playlistTitles.empty() ? QString() : QString::fromStdString(prepared.playlistTitles.back());
    overview[QStringLiteral("targetPlaylist")] = QString::fromStdString(prepared.targetPlaylist);
    overview[QStringLiteral("playlistExists")] = prepared.playlistExists;
    overview[QStringLiteral("nameNeeded")] = prepared.nameNeeded;
    overview[QStringLiteral("nameNeededWhy")] = QString::fromStdString(prepared.nameNeededWhy);
    overview[QStringLiteral("suggestedName")] = QString::fromStdString(prepared.suggestedName);
    overview[QStringLiteral("existingChoice")] = existingName(m_request.choices.existing);
    overview[QStringLiteral("newName")] = QString::fromStdString(m_request.choices.newName);
    overview[QStringLiteral("newNameRefused")] = QString::fromStdString(prepared.newNameRefused);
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
    m_prepare.cancel();
}

void PlaylistExportController::dropStaged()
{
    if (m_session && !m_staged.empty() && !m_session->writing()) {
        m_session->unstageAll(stillStaged());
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

void PlaylistExportController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

}  // namespace seabass::gui
