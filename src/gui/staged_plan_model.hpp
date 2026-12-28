// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <utility>
#include <vector>

#include "gui/edit/changed_since_chosen.hpp"

namespace seabass::gui
{

// The slice of a plan list model that StagedCueEditController drives:
// enough to find a row's stable key, mark it staged, and drop it once its
// change reached the stick -- without the base controller ever learning
// whether the rows are duplicate-consolidation plans or cross-catalog
// sync plans.
//
// Deliberately not a QObject: ConsolidationPlanListModel and
// SyncPlanListModel already inherit QAbstractListModel, and QML talks to
// them through that. Only the controller base talks through this one, so
// it stays a plain abstract class with no metaobject of its own.
class StagedPlanModel
{
public:
    virtual ~StagedPlanModel() = default;

    virtual int planCount() const = 0;

    // A row's identity across rescans -- what StagedCueEditController
    // files its staged changes under. Must stay the same for the same
    // underlying group/target even when the row's index moves, since a
    // rescan rebuilds the list while staged changes outlive it.
    virtual QString planKeyAt(int index) const = 0;

    virtual void setStaged(int index, bool staged, const QString &description) = 0;
    // The same for many rows, each with its description. A
    // model whose view or counts follow every call may tell them once.
    virtual void setStagedRows(const std::vector<std::pair<int, QString>> &rows, bool staged)
    {
        for (const auto &[index, description] : rows) {
            setStaged(index, staged, description);
        }
    }
    virtual void removePlanAt(int index) = 0;

    // Drops every row's staged mark without removing any row -- what a
    // session-wide discard leaves behind. A row changed since it was chosen
    // (below) shows that again.
    virtual void clearStaged() = 0;

    // --- rows whose choice no longer stands (#425) ---------------------
    //
    // A save left them alone because the stick had changed since they were
    // chosen. The model keeps them by key over its own rescans; the base
    // controller fills and empties the marks.

    // Every key a row is known by for this: the tracks it is about, where
    // planKeyAt() alone would lose it once the plan turns round.
    virtual QStringList markKeysAt(int index) const { return {planKeyAt(index)}; }

    // Whether the row is one of them. A model may say no for a staged row,
    // which was chosen again.
    virtual bool changedSinceChosen(int index) const
    {
        return !m_changed.isEmpty() && m_changed.hasAny(markKeysAt(index));
    }

    void markChangedSinceChosen(const QStringList &keys)
    {
        m_changed.add(keys);
        applyChangedMarks();
    }
    // The person took the row again.
    void forgetChangedSinceChosen(int index)
    {
        if (!m_changed.isEmpty() && m_changed.forget(markKeysAt(index))) {
            applyChangedMarks();
        }
    }
    void clearChangedSinceChosen()
    {
        if (!m_changed.isEmpty()) {
            m_changed.clear();
            applyChangedMarks();
        }
    }

protected:
    // The marks moved: untick every marked row (nothing computed anew is
    // staged unseen) and tell the view. Called again harmlessly.
    virtual void applyChangedMarks() {}

    ChangedSinceChosen m_changed;
};

}  // namespace seabass::gui
