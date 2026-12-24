// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/staged_cue_edit_controller.hpp"

#include <algorithm>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/staged_plan_model.hpp"

namespace seabass::gui
{

StagedCueEditController::StagedCueEditController(QObject *parent) : QObject(parent) {}

// Out of line: the header only forward-declares PendingChange and
// LibraryEditSession, so the implicit destructor cannot be generated there.
StagedCueEditController::~StagedCueEditController() = default;

bool StagedCueEditController::writing() const
{
    return m_session && m_session->writing();
}

bool StagedCueEditController::canUndo() const
{
    return m_session && m_session->canUndo();
}

void StagedCueEditController::cancelScan()
{
    if (scanCancellable()) {
        // Over at once; scanCancelled() comes from the scan's ending.
        m_scan.cancel();
    }
}

std::shared_ptr<QtProgressReporter> StagedCueEditController::makeReporter()
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
    // One announcement per scan (#58): the task folds its reads and its
    // own passes onto one bar (application::PhasedProgress), names each
    // stretch as a phase, and the count only ever goes up.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            setScanLabel(label);
            setScanProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setScanLabel(label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal);
        }
    });
    return reporter;
}

void StagedCueEditController::attachSessionForPath(const QString &path)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(path));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
        // Another stick: what a save left alone on the last one says
        // nothing about this one's rows.
        stagedPlanModel()->clearChangedSinceChosen();
    }
    m_session = session;
    // The session may have a save to undo already, one kept from a page
    // since left (#79): its own canUndoChanged went before this listened.
    emit canUndoChanged();
    if (!m_session) {
        return;
    }
    connect(m_session, &LibraryEditSession::stateChanged, this, &StagedCueEditController::writingChanged);
    connect(m_session, &LibraryEditSession::canUndoChanged, this, &StagedCueEditController::canUndoChanged);
    connect(m_session, &LibraryEditSession::changeApplied, this,
            &StagedCueEditController::onSessionChangeApplied);
    connect(m_session, &LibraryEditSession::changesDiscarded, this,
            &StagedCueEditController::onSessionChangesDiscarded);
}

void StagedCueEditController::markIfChangedSinceChosen(const QString &changeId)
{
    // Told after the save, with the ids and their reasons already known.
    if (!m_session || !m_session->lastChangedSinceStagedIds().contains(changeId)) {
        return;
    }
    StagedPlanModel *model = stagedPlanModel();
    QStringList keys;
    for (const auto &[key, info] : m_stagedByKey) {
        if (info.changeId != changeId) {
            continue;
        }
        keys << key;
        // Not listed any more: a rescan dropped it, and its key is all
        // there is.
        if (const int index = indexOfStagedKey(key); index >= 0) {
            keys << model->markKeysAt(index);
        }
    }
    model->markChangedSinceChosen(keys);
}

void StagedCueEditController::onSessionChangeApplied(const QString &changeId)
{
    if (changeId == QStringLiteral("undo:last-save")) {
        stagedPlanModel()->clearChangedSinceChosen();
        reanalyzeAfterUndo();  // prior file bytes are back; the plan list is stale
        return;
    }
    markIfChangedSinceChosen(changeId);
    for (auto it = m_stagedByKey.begin(); it != m_stagedByKey.end(); ++it) {
        if (it->second.changeId != changeId) {
            continue;
        }
        // That row's cues reached the stick, so it has nothing left to
        // show: both features drop a row whose change landed rather than
        // waiting for the next scan.
        int index = indexOfStagedKey(it->first);
        m_stagedByKey.erase(it);
        if (index >= 0) {
            stagedPlanModel()->removePlanAt(index);
        }
        clearStagedStatusIfNothingStaged();
        emit stagedChanged();
        // Told after the save, with the ids it skipped already known.
        if (m_session && m_session->lastSkippedIds().contains(changeId)) {
            onStagedChangeLeftAlone();
        }
        onStagedChangeApplied(index >= 0);
        break;
    }
}

void StagedCueEditController::onSessionChangesDiscarded()
{
    m_stagedByKey.clear();
    stagedPlanModel()->clearStaged();
    stagedPlanModel()->clearChangedSinceChosen();
    clearStagedStatusIfNothingStaged();
    emit stagedChanged();
    onStagedCleared();
}

int StagedCueEditController::indexOfStagedKey(const QString &key)
{
    StagedPlanModel *model = stagedPlanModel();
    for (int i = 0; i < model->planCount(); ++i) {
        if (model->planKeyAt(i) == key) {
            return i;
        }
    }
    return -1;
}

bool StagedCueEditController::stageChange(int index, const QString &key, std::unique_ptr<PendingChange> change)
{
    if (!m_session) {
        setErrorMessage("This stick's library could not be identified; nothing was changed.");
        return false;
    }
    if (m_session->writing()) {
        // What runs, and what to do meanwhile: a save in the background
        // (#371) has no dialog on screen that says it.
        setErrorMessage(m_session->writeRefusalText());
        return false;
    }
    QString changeId = change->id();
    QString description = change->description();
    if (!m_session->stage(std::move(change))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    m_stagedByKey[key] = {changeId, description};
    stagedPlanModel()->setStaged(index, true, description);
    stagedPlanModel()->forgetChangedSinceChosen(index);
    emit stagedChanged();
    return true;
}

void StagedCueEditController::unstage(int index)
{
    // Refused by the session while it writes: the model keeps the row too.
    if (m_session && m_session->writing()) {
        return;
    }
    StagedPlanModel *model = stagedPlanModel();
    if (index < 0 || index >= model->planCount()) {
        return;
    }
    auto it = m_stagedByKey.find(model->planKeyAt(index));
    if (it == m_stagedByKey.end()) {
        return;
    }
    if (m_session) {
        m_session->unstage(it->second.changeId);
    }
    m_stagedByKey.erase(it);
    model->setStaged(index, false, QString());
    clearStagedStatusIfNothingStaged();
    emit stagedChanged();
}

void StagedCueEditController::undoLastOperation()
{
    if (busy() || !m_session) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    m_session->undoLastSave();
}

void StagedCueEditController::setScanProgress(int current, int total)
{
    if (m_scanCurrent == current && m_scanTotal == total) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

void StagedCueEditController::setScanLabel(const QString &label)
{
    if (m_scanLabel == label) {
        return;
    }
    m_scanLabel = label;
    emit scanProgressChanged();
}

void StagedCueEditController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void StagedCueEditController::setStagedStatusMessage(const QString &message)
{
    setStatusMessage(message);
    m_statusIsAboutStaging = !message.isEmpty();
}

void StagedCueEditController::clearStagedStatusIfNothingStaged()
{
    if (m_statusIsAboutStaging && m_stagedByKey.empty() && otherStagedCount() == 0) {
        setStatusMessage({});
    }
}

void StagedCueEditController::setStatusMessage(const QString &message)
{
    m_statusIsAboutStaging = false;
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
