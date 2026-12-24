// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QSet>
#include <QString>
#include <QStringList>

#include <algorithm>

namespace seabass::gui
{

// The rows of a page whose change the last saves left alone because the
// stick held something else than what the person had chosen on (#425,
// LeftAloneReason::ChangedSinceStaged). Read again, such a row comes back
// with what the stick holds now: marked, not ticked, and taken by no "all"
// button, until the person takes that very row again, or the page turns to
// another stick. Undo Last Save and Discard leave the marks: what changed was
// on the stick before the save, so it is there after either.
//
// By key, never by index: a list read again is a new list. A row may have
// several keys (every track it is about), and one of them is enough, so a
// row whose direction turned round, or a group that lost a copy, is still
// known. That can mark a neighbour that shares a track: one look too many,
// never one too few.
//
// Lives and dies with its page: nothing of it is asked about on leaving.
class ChangedSinceChosen
{
public:
    bool isEmpty() const { return m_keys.isEmpty(); }

    bool has(const QString &key) const { return m_keys.contains(key); }

    bool hasAny(const QStringList &keys) const
    {
        return !m_keys.isEmpty()
            && std::any_of(keys.begin(), keys.end(), [this](const QString &key) { return m_keys.contains(key); });
    }

    void add(const QStringList &keys)
    {
        for (const QString &key : keys) {
            if (!key.isEmpty()) {
                m_keys.insert(key);
            }
        }
    }

    // True when any of them was held.
    bool forget(const QStringList &keys)
    {
        bool any = false;
        for (const QString &key : keys) {
            any = m_keys.remove(key) || any;
        }
        return any;
    }

    void clear() { m_keys.clear(); }

private:
    QSet<QString> m_keys;
};

}  // namespace seabass::gui
