// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/direct_write_hold.hpp"

#include "gui/edit/edit_session_registry.hpp"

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
                                                                 const QStringList &readOnlyIds)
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
    for (const QString &id : libraryIds) {
        if (id.isEmpty() || m_held.contains(id)) {
            continue;
        }
        if (auto refusal = kind == Kind::Shared ? registry->enterSharedHold(id, stickLabel)
                                                : registry->enterDirectWrite(id, stickLabel, kind, !readOnlyIds.contains(id))) {
            // Nothing ran: the locks taken so far wrote nothing either.
            release(true);
            m_refusedLibraryId = id;
            m_retry = std::move(retry);
            return refusal;
        }
        m_held.push_back(id);
    }
    m_refusedLibraryId.clear();
    m_retry = nullptr;
    return std::nullopt;
}

void DirectWriteHold::release(bool succeeded)
{
    if (m_held.isEmpty()) {
        return;
    }
    auto *registry = EditSessionRegistry::instance();
    for (const QString &id : m_held) {
        if (m_kind == Kind::Shared) {
            registry->leaveSharedHold(id);
        } else {
            registry->leaveDirectWrite(id, succeeded);
        }
    }
    m_held.clear();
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
