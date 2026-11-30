// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>

#include <functional>
#include <map>

namespace seabass::gui
{

// The listen passes running in this process (Matching, Experimental;
// gui/mix_fit_controller.hpp), for the window: closing it while one runs
// asks whether to cancel listening rather than refusing without a word,
// which it does for every other write. A pass is here from its start
// until its hold on the stick is given back, also when its controller
// went first and the pass ends on its own (then it is stopping, and
// there is nothing left to cancel). Main thread only.
class ListenPasses : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool running READ running NOTIFY changed)
    // Every running pass is already stopping: nothing to ask.
    Q_PROPERTY(bool stopping READ stopping NOTIFY changed)
    // How many run: each holds one direct write on its stick.
    Q_PROPERTY(int count READ count NOTIFY changed)

public:
    static ListenPasses *instance();
    static ListenPasses *create(QQmlEngine *, QJSEngine *);

    bool running() const { return !m_passes.empty(); }
    bool stopping() const;
    int count() const { return static_cast<int>(m_passes.size()); }
    // Every running pass told to stop after the tracks in hand.
    Q_INVOKABLE void cancelAll();

    // A pass started: `cancel` stops it. The key names it from then on.
    int add(std::function<void()> cancel);
    // It is stopping; with no cancel left where its controller went.
    void setStopping(int key, bool stopping);
    void forgetCancel(int key);
    // Its hold was given back.
    void remove(int key);

signals:
    void changed();

private:
    ListenPasses() = default;
    struct Pass
    {
        std::function<void()> cancel;
        bool stopping = false;
    };
    std::map<int, Pass> m_passes;
    int m_next = 1;
};

}  // namespace seabass::gui
