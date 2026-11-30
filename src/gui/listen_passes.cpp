// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/listen_passes.hpp"

#include <algorithm>

#include "gui/mix_fit_controller.hpp"

namespace seabass::gui
{

ListenPasses *ListenPasses::instance()
{
    static ListenPasses *passes = new ListenPasses();
    return passes;
}

ListenPasses *ListenPasses::create(QQmlEngine *, QJSEngine *)
{
    ListenPasses *passes = instance();
    QJSEngine::setObjectOwnership(passes, QJSEngine::CppOwnership);
    return passes;
}

void ListenPasses::cancelAll()
{
    // A copy: a cancel may end a pass, and with it its entry, at once.
    const std::vector<MixFitController *> running = m_running;
    for (MixFitController *controller : running) {
        controller->cancel();
    }
}

void ListenPasses::setRunning(MixFitController *controller, bool running)
{
    const bool was = this->running();
    const auto at = std::find(m_running.begin(), m_running.end(), controller);
    if (running && at == m_running.end()) {
        m_running.push_back(controller);
    } else if (!running && at != m_running.end()) {
        m_running.erase(at);
    }
    if (was != this->running()) {
        emit runningChanged();
    }
}

}  // namespace seabass::gui
