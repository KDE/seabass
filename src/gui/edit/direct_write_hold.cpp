// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/direct_write_hold.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

DirectWriteHold::~DirectWriteHold()
{
    release();
}

std::optional<DirectWriteHold::Refusal> DirectWriteHold::acquire(const QStringList &libraryIds,
                                                                 const QString &stickLabel,
                                                                 std::function<void()> retry,
                                                                 const QStringList &writePaths,
                                                                 const QStringList &expectedStrongIds, Kind kind,
                                                                 const QStringList &readOnlyIds,
                                                                 const QString &purpose, const QString &jobRoot)
{
    release();
    m_kind = kind;
    auto *registry = EditSessionRegistry::instance();
    for (int i = 0; i < libraryIds.size() && i < writePaths.size(); ++i) {
        const QString why = registry->writeRefusalFor(libraryIds[i], writePaths[i],
                                                      i < expectedStrongIds.size() ? expectedStrongIds[i] : QString());
        if (!why.isEmpty()) {
            m_refusedLibraryId = libraryIds[i];
            m_retry = nullptr;
            return Refusal{Refusal::Kind::NotTheStick, {}, why};
        }
    }
    for (int index = 0; index < libraryIds.size(); ++index) {
        const QString &id = libraryIds[index];
        if (id.isEmpty() || m_held.contains(id)) {
            continue;
        }
        const bool readOnly = readOnlyIds.contains(id);
        const bool hadMark = !registry->writeWhenPulled(id).isEmpty();
        // The job's purpose goes with the library of the stick it has, the
        // first, not with another it reads (a restore's archive).
        const bool jobsStick = index == 0 && !purpose.isEmpty();
        if (auto refusal = kind == Kind::Shared
                ? registry->enterSharedHold(id, stickLabel)
                : registry->enterDirectWrite(id, stickLabel, kind, !readOnly, jobsStick ? purpose : QString(),
                                             jobsStick ? jobRoot : QString())) {
            // Nothing ran: the locks taken so far wrote nothing either.
            releaseNothingWritten();
            m_refusedLibraryId = id;
            m_retry = std::move(retry);
            return refusal;
        }
        m_held.push_back(id);
        if (readOnly) {
            m_readOnly.push_back(id);
        } else if (!hadMark && kind != Kind::Shared) {
            m_markAdded.push_back(id);
        }
    }
    if (!purpose.isEmpty() && !jobRoot.isEmpty()) {
        m_job = infrastructure::StickJobGate::instance().hold(pathFromQString(jobRoot), purpose.toStdString());
    }
    m_refusedLibraryId.clear();
    m_retry = nullptr;
    return std::nullopt;
}

void DirectWriteHold::release(bool succeeded)
{
    releaseAs(succeeded, false);
}

void DirectWriteHold::releaseNothingWritten()
{
    releaseAs(false, true);
}

void DirectWriteHold::releaseAs(bool succeeded, bool nothingWritten)
{
    // First: the stick is the job's no longer, whatever else is held.
    m_job.reset();
    if (m_held.isEmpty()) {
        return;
    }
    auto *registry = EditSessionRegistry::instance();
    for (const QString &id : m_held) {
        if (m_kind == Kind::Shared) {
            registry->leaveSharedHold(id);
        } else if (m_readOnly.contains(id)) {
            // Only read, so whatever the run's outcome it wrote nothing here.
            registry->leaveDirectWriteNothingWritten(id, false);
        } else if (nothingWritten) {
            registry->leaveDirectWriteNothingWritten(id, m_markAdded.contains(id));
        } else {
            registry->leaveDirectWrite(id, succeeded);
        }
    }
    m_held.clear();
    m_readOnly.clear();
    m_markAdded.clear();
}

void DirectWriteHold::retryLockedAction()
{
    std::function<void()> retry = std::move(m_retry);
    m_retry = nullptr;
    if (retry) {
        retry();
    }
}

}  // namespace seabass::gui
