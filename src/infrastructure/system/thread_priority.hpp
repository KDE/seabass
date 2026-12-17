// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Header only: the analysis that calls it is built into many targets that
// each list its sources, and this adds none.

#if defined(__linux__)
#include <cerrno>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure::system
{

// How far below normal a background thread goes on Linux: its nice value,
// added to the process's. At +10 the scheduler weighs it at about a tenth
// of a normal thread when both want the same core.
inline constexpr int BackgroundNiceSteps = 10;

// The same on macOS: the relative priority within the thread's QoS class,
// from 0 down to QOS_MIN_RELATIVE_PRIORITY (-15).
inline constexpr int BackgroundRelativePriority = -15;

// Puts the calling thread below normal priority, for work the person does
// not wait on second by second (the analysis of an import, while its files
// are copied and the window is used): it still takes every core nothing
// else wants, and gives way to the ones that do. Only the calling thread,
// and the threads it starts afterwards, inherit it.
//   Linux: the thread's own nice value (setpriority on its thread id).
//   macOS: the default QoS class at its lowest relative priority. Not the
//   utility class: on Apple Silicon that moves the thread to the efficiency
//   cores, and the analysis would take far longer on an idle machine.
//   Windows: THREAD_PRIORITY_BELOW_NORMAL.
// Not undone: an unprivileged process cannot raise its priority again on
// Linux, so call it only on a thread that ends with the work. True when
// the system took it.
inline bool lowerThisThreadPriority()
{
#if defined(__linux__)
    const auto self = static_cast<id_t>(::syscall(SYS_gettid));
    errno = 0;
    const int now = ::getpriority(PRIO_PROCESS, self);
    if (now == -1 && errno != 0) {
        return false;
    }
    const int lower = now + BackgroundNiceSteps > 19 ? 19 : now + BackgroundNiceSteps;
    return ::setpriority(PRIO_PROCESS, self, lower) == 0;
#elif defined(__APPLE__)
    return ::pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, BackgroundRelativePriority) == 0;
#elif defined(_WIN32)
    return ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) != 0;
#else
    return false;
#endif
}

}  // namespace seabass::infrastructure::system
