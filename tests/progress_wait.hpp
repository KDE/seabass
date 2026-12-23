// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Waits on a long job (a save, an import, a restore) for as long as the
// object doing it keeps showing signs of life.
//
// A fixed deadline fails a healthy job on a busy machine. On a build host
// whose one disk is stalled on IO more than half the time (frame,
// 2026-12-19: /proc/pressure/io full avg60 59%), a save that fsyncs often
// can sit silent for minutes: that is a slow disk, not a broken save. So
// the deadline counts quiet time instead: every signal the object emits
// (writeProgressChanged, progressChanged, stateChanged, ...) starts the
// quiet clock again, and the wait fails only after the object has said
// nothing for the whole quiet window, five minutes (twenty on Windows),
// well past any disk stall seen. A total cap of three quiet windows (two
// on Windows) ends a job that keeps talking but never finishes. A real hang
// still fails within the quiet window. ctest's TIMEOUT for the tests that
// wait here has to be longer than the cap, or the test is ended before it
// can say what it waited for (CMakeLists.txt, the TIMEOUT block).

#include "wait_until.hpp"

#include <QElapsedTimer>
#include <QMetaMethod>
#include <QMetaObject>
#include <QObject>
#include <QSignalSpy>

#include <functional>
#include <memory>
#include <vector>

namespace seabass::tests {

template <typename Object, typename Signal>
bool waitFor(Object *object, Signal signal, const std::function<bool()> &done)
{
    // The awaited signal ends a wait early; every signal counts as life.
    QSignalSpy awaited(object, signal);
    std::vector<std::unique_ptr<QSignalSpy>> life;
    const QMetaObject *meta = object->metaObject();
    for (int i = QObject::staticMetaObject.methodCount(); i < meta->methodCount(); ++i) {
        const QMetaMethod method = meta->method(i);
        if (method.methodType() == QMetaMethod::Signal) {
            life.push_back(std::make_unique<QSignalSpy>(object, method));
        }
    }
    const auto heard = [&] {
        qsizetype total = 0;
        for (const auto &spy : life) {
            total += spy->count();
        }
        return total;
    };
#if defined(_WIN32)
    // A Windows Debug build imports and analyses several times slower
    // than Linux (#208).
    constexpr qint64 quietMs = 20 * 60 * 1000;
    constexpr qint64 totalMs = 2 * quietMs;
#else
    constexpr qint64 quietMs = 5 * 60 * 1000;
    constexpr qint64 totalMs = 3 * quietMs;
#endif
    QElapsedTimer sinceStart;
    QElapsedTimer sinceHeard;
    sinceStart.start();
    sinceHeard.start();
    qsizetype lastHeard = heard();
    while (!done() && sinceHeard.elapsed() < quietMs && sinceStart.elapsed() < totalMs) {
        awaited.wait(5000);
        const qsizetype now = heard();
        if (now != lastHeard) {
            lastHeard = now;
            sinceHeard.restart();
        }
    }
    return done();
}

}  // namespace seabass::tests
