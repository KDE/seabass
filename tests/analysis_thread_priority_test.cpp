// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The analysis of an import runs below normal priority, so the copy ahead
// of its files and the window go first (lowerThisThreadPriority()):
//   1. the call lowers the calling thread, and no other;
//   2. analyseFiles() runs every analyser on a lowered thread, with one
//      worker and with three, and leaves its caller's thread as it was;
//   3. Linux: measured. Two threads that only count, on one core for a
//      second, the one lowered: the normal one does most of the work.

#include <QCoreApplication>
#include <QTemporaryDir>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/track_import_prepare.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/thread_priority.hpp"

using namespace seabass;

namespace
{

int failures = 0;

// What the test returns when it could not measure: ctest's SKIP_RETURN_CODE
// for it (CMakeLists.txt).
constexpr int SkipReturnCode = 77;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// The calling thread's priority, as the system reports it. Bigger is
// lower on Linux (nice); on macOS the relative priority within the default
// QoS class (another class, such as utility, reads as 1000, never lowered);
// on Windows the priority.
int thisThreadPriority()
{
#if defined(__linux__)
    errno = 0;
    return ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)));
#elif defined(__APPLE__)
    qos_class_t cls = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    if (::pthread_get_qos_class_np(::pthread_self(), &cls, &relative) != 0) {
        return 1000;
    }
    if (cls == QOS_CLASS_DEFAULT || cls == QOS_CLASS_UNSPECIFIED) {
        return relative;
    }
    return cls == QOS_CLASS_USER_INITIATED || cls == QOS_CLASS_USER_INTERACTIVE ? 0 : 1000;
#elif defined(_WIN32)
    return ::GetThreadPriority(::GetCurrentThread());
#else
    return 0;
#endif
}

bool isLowered(int priority, int normal)
{
#if defined(__linux__)
    return priority > normal;
#elif defined(__APPLE__)
    // Lowered within the default class, not moved to the utility class
    // (efficiency cores on Apple Silicon).
    return priority < normal && priority == seabass::infrastructure::system::BackgroundRelativePriority;
#elif defined(_WIN32)
    (void)normal;
    return priority == THREAD_PRIORITY_BELOW_NORMAL;
#else
    (void)priority;
    (void)normal;
    return true;
#endif
}

void testTheCallLowersOnlyTheCallingThread()
{
    const int normal = thisThreadPriority();
    int inThread = normal;
    bool took = false;
    std::thread([&]() {
        took = infrastructure::system::lowerThisThreadPriority();
        inThread = thisThreadPriority();
    }).join();
    check(took, "case 1: the system takes the lower priority");
    check(isLowered(inThread, normal), "case 1: the thread is lowered (" + std::to_string(inThread) + ")");
    check(thisThreadPriority() == normal, "case 1: the caller's thread is as it was");
}

void testEveryAnalyserRunsLowered(int jobs)
{
    const int normal = thisThreadPriority();
    const auto caller = std::this_thread::get_id();
    std::mutex seen;
    std::vector<int> priorities;
    bool onCaller = false;
    const gui::ImportAnalyser analyser = [&](const std::string &, const application::CancellationToken &,
                                             std::string *) -> std::shared_ptr<const gui::ImportAnalysis> {
        const std::lock_guard<std::mutex> lock(seen);
        priorities.push_back(thisThreadPriority());
        onCaller = onCaller || std::this_thread::get_id() == caller;
        return nullptr;
    };
    const std::vector<std::string> files{"/nonexistent/a.mp3", "/nonexistent/b.mp3", "/nonexistent/c.mp3",
                                         "/nonexistent/d.mp3", "/nonexistent/e.mp3"};
    application::CancellationToken cancel;
    gui::analyseFiles(files, analyser, jobs, cancel, {});
    const std::string with = " (" + std::to_string(jobs) + " jobs)";
    check(priorities.size() == files.size(), "case 2: every file is analysed" + with);
    for (const int priority : priorities) {
        check(isLowered(priority, normal),
              "case 2: an analyser ran at " + std::to_string(priority) + ", not lowered" + with);
    }
    check(!onCaller, "case 2: no analyser runs on the caller's thread" + with);
    check(thisThreadPriority() == normal, "case 2: the caller's thread is as it was" + with);
}

#if defined(__linux__)
// Two threads on one core, each counting for a second; the second lowered
// as the analysis is. Prints the share the normal one got.
void testMeasuredOnOneCore()
{
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        std::cout << "case 3: the cores this may run on cannot be read; not measured\n";
        return;
    }
    int core = -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            core = cpu;
            break;
        }
    }
    check(core >= 0, "case 3: a core to run on");
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};
    std::uint64_t counted[2] = {0, 0};
    const auto counter = [&](int which) {
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(core, &one);
        ::pthread_setaffinity_np(::pthread_self(), sizeof(one), &one);
        if (which == 1) {
            infrastructure::system::lowerThisThreadPriority();
        }
        ready.fetch_add(1);
        while (!go.load()) {
        }
        std::uint64_t n = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            ++n;
        }
        counted[which] = n;
    };
    std::thread normal(counter, 0);
    std::thread lowered(counter, 1);
    while (ready.load() < 2) {
        std::this_thread::yield();
    }
    go.store(true);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    stop.store(true);
    normal.join();
    lowered.join();
    const double share = static_cast<double>(counted[0]) / static_cast<double>(counted[0] + counted[1] + 1);
    std::cout << "case 3: on one core for 1 s the normal thread did " << static_cast<int>(share * 100.0 + 0.5)
              << "% of the counting, the lowered one the rest\n";
    // Each nice step weighs about 1.25 times less: ten steps (110 against
    // 1024) give the normal thread some 90 %, nine (from nice 10 to the
    // 19 cap, as under "nice ctest") some 88 %, one some 56 %. The bound is
    // halfway from 50 % (the lowering did nothing) to that.
    const int startedAt = thisThreadPriority();
    const int steps = std::min(19, startedAt + infrastructure::system::BackgroundNiceSteps) - startedAt;
    const double ratio = std::pow(1.25, steps);
    const double expected = ratio / (1.0 + ratio);
    const double bound = 0.5 + (expected - 0.5) / 2.0;
    check(share > bound, "case 3: the normal thread goes first on a shared core (needs over "
                             + std::to_string(static_cast<int>(bound * 100.0 + 0.5)) + "%, lowered by "
                             + std::to_string(steps) + " steps)");
}

// The threads that close files later are started once and kept. Were the
// first file handed over by a lowered analysis worker, and the threads
// started then, they would inherit its priority for the rest of the run,
// and the closes of every later save would wait behind the analysis.
void testDeferredClosesRunAtNormalPriority()
{
    const int normal = thisThreadPriority();
    QTemporaryDir dir;
    check(dir.isValid(), "case 4: a folder to write in");
    const std::string path = dir.filePath(QStringLiteral("closed-later.bin")).toStdString();
    std::thread([&] {
        infrastructure::system::lowerThisThreadPriority();
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        check(fd >= 0, "case 4: the file opens");
        if (fd >= 0) {
            infrastructure::closeLater(fd, path, "some bytes");
        }
        infrastructure::drainDeferredCloses();
    }).join();
    int found = 0;
    for (const auto &task : std::filesystem::directory_iterator("/proc/self/task")) {
        std::ifstream comm(task.path() / "comm");
        std::string name;
        std::getline(comm, name);
        if (name != "seabass-close") {
            continue;
        }
        ++found;
        errno = 0;
        const int priority = ::getpriority(PRIO_PROCESS, static_cast<id_t>(std::stoi(pathToUtf8(task.path().filename()))));
        check(priority == normal, "case 4: a thread that closes files later runs at " + std::to_string(priority)
                                      + ", not at the process's " + std::to_string(normal));
    }
    check(found > 0, "case 4: the threads that close files later are there");
}
#endif

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // As the application's main() does (case 4 checks it holds).
    infrastructure::startDeferredCloses();
    // The lowering is relative: the process's nice plus ten, at most 19.
    // Started at 19 (the lowest), nothing can go lower, so cases 1 to 3
    // cannot run: the test then reports itself skipped (SkipReturnCode,
    // which ctest shows as Skipped), never passed. Anywhere below 19,
    // as under "nice ctest" at 10, they run and need the workers strictly
    // lower than the process.
    bool roomToLower = true;
#if defined(__linux__)
    if (const int startedAt = thisThreadPriority(); startedAt >= 19) {
        roomToLower = false;
        std::cout << "SKIPPED cases 1 to 3: this runs at nice " << startedAt
                  << ", the lowest, so no thread can be lowered further. Run it at nice 18 or less.\n";
    }
#endif
    if (roomToLower) {
        testTheCallLowersOnlyTheCallingThread();
        testEveryAnalyserRunsLowered(1);
        testEveryAnalyserRunsLowered(3);
#if defined(__linux__)
        testMeasuredOnOneCore();
#endif
    }
#if defined(__linux__)
    testDeferredClosesRunAtNormalPriority();
#endif
    if (failures != 0) {
        std::cerr << failures << " FAILED\n";
        return EXIT_FAILURE;
    }
    if (!roomToLower) {
        return SkipReturnCode;
    }
    std::cout << "ALL PASSED\n";
    return EXIT_SUCCESS;
}
