// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Stands in for a staged change whose track changed on the stick since it
// was staged: staged under the real one's id and owner, it takes its place,
// writes nothing and says so (#425). The real checks are
// stale_cues_after_return_test's.

#pragma once

#include <QString>
#include <QStringList>

#include <memory>
#include <utility>

#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::tests
{

class LeavesAlone : public gui::PendingChange
{
public:
    LeavesAlone(QString id, QString owner) : m_id(std::move(id)), m_owner(std::move(owner)) {}
    QString id() const override { return m_id; }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("leaves alone"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override
    {
        return gui::ChangeOutcome::leaveAlone(gui::LeftAloneReason::ChangedSinceStaged);
    }

private:
    QString m_id;
    QString m_owner;
};

// Puts one in the place of everything `session` has staged.
inline bool leaveAllStagedAlone(gui::LibraryEditSession &session)
{
    const QStringList ids = session.pendingIds();
    for (const QString &id : ids) {
        if (!session.stage(std::make_unique<LeavesAlone>(id, session.editorOwner()))) {
            return false;
        }
    }
    return !ids.isEmpty();
}

}  // namespace seabass::tests
