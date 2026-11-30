// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>

#include <vector>

namespace seabass::gui
{

class MixFitController;

// The listen passes running in this process (Matching, Experimental;
// gui/mix_fit_controller.hpp), for the window: closing it while one runs
// asks whether to cancel listening rather than refusing without a word,
// which it does for every other write. A controller tells it when its
// pass starts and when it has ended. Main thread only.
class ListenPasses : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)

public:
    static ListenPasses *instance();
    static ListenPasses *create(QQmlEngine *, QJSEngine *);

    bool running() const { return !m_running.empty(); }
    // Every running pass told to stop after the tracks in hand.
    Q_INVOKABLE void cancelAll();

    void setRunning(MixFitController *controller, bool running);

signals:
    void runningChanged();

private:
    ListenPasses() = default;
    std::vector<MixFitController *> m_running;
};

}  // namespace seabass::gui
