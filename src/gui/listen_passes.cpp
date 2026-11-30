// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/listen_passes.hpp"

#include <utility>
#include <vector>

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

bool ListenPasses::stopping() const
{
    if (m_passes.empty()) {
        return false;
    }
    for (const auto &[key, pass] : m_passes) {
        if (!pass.stopping) {
            return false;
        }
    }
    return true;
}

void ListenPasses::cancelAll()
{
    // Copies: a cancel may change the passes at once.
    std::vector<std::function<void()>> cancels;
    for (const auto &[key, pass] : m_passes) {
        if (pass.cancel) {
            cancels.push_back(pass.cancel);
        }
    }
    for (const auto &cancel : cancels) {
        cancel();
    }
}

int ListenPasses::add(std::function<void()> cancel)
{
    const int key = m_next++;
    m_passes[key] = Pass{std::move(cancel), false};
    emit changed();
    return key;
}

void ListenPasses::setStopping(int key, bool stopping)
{
    const auto found = m_passes.find(key);
    if (found != m_passes.end() && found->second.stopping != stopping) {
        found->second.stopping = stopping;
        emit changed();
    }
}

void ListenPasses::forgetCancel(int key)
{
    const auto found = m_passes.find(key);
    if (found != m_passes.end()) {
        found->second.cancel = {};
    }
}

void ListenPasses::remove(int key)
{
    if (m_passes.erase(key) > 0) {
        emit changed();
    }
}

}  // namespace seabass::gui
