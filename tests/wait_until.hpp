// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Needs Qt Core only; for a long job that signals how far it is, see
// waitFor() in progress_wait.hpp.

#include "hang_limit.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>

#include <chrono>
#include <functional>
#include <thread>

namespace seabass::tests
{

// Turns the event loop until `done`, for what no one signal of one object
// tells. Fails only at the limit of a hang; the caller checks the answer and
// says what it waited for.
inline bool waitUntil(const std::function<bool()> &done, int limitMs = HangLimitMs)
{
    QElapsedTimer waited;
    waited.start();
    while (!done() && waited.elapsed() < limitMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

}  // namespace seabass::tests
