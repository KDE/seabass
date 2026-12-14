// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Two hooks for tools/backup_bench.cpp, which measures a full stick backup
// (BackupStick::execute) before and after a change to its speed. Neither
// does anything in the app: the switch is off and the timings pointer null
// unless the bench sets them.
//
// 1. The old/new switch (BB_OLD=1 in the bench).
//
//    A speedup of the backup path keeps the code it replaces and asks
//    oldBackupPath() which one to run:
//
//        if (oldBackupPath()) {
//            ... the code as it was ...
//        } else {
//            ... the faster code ...
//        }
//
//    so that one binary measures both, on the same image, in the same run
//    of tools/backup-bench.sh. The app never sets it, so it always takes the
//    new code. Meant for the speedups planned after the bench (hashing on a
//    second thread for entries of 1 MiB and up, the database set's second
//    pass overlapped with hashing, verifyCrc on a thread, small files read
//    in parallel); each takes this one switch rather than one of its own,
//    and an old branch goes once its speedup has proven itself.
//
// 2. Step timings, collected only while backupStepTimesForBench points
//    somewhere. Each figure is wall time on the backup's own thread, so work
//    moved to another thread shows up as the time spent waiting for it.
//    Every appended entry counts, database members included: the bench
//    splits the figures per phase by reading them at each phase change.

#include <atomic>
#include <chrono>
#include <cstdint>

namespace seabass::infrastructure::stick_backup
{

inline std::atomic<bool> oldBackupPathSelected{false};

// True: take the code as it was before the backup speedups.
inline bool oldBackupPath()
{
    return oldBackupPathSelected.load(std::memory_order_relaxed);
}

inline void setOldBackupPath(bool old)
{
    oldBackupPathSelected.store(old, std::memory_order_relaxed);
}

struct BackupStepTimes
{
    // ArchiveUpdater::appendFile and Zip64Writer::EntrySink::write.
    double read = 0;    // EntrySource::read, the bytes off the stick
    double crc = 0;     // CRC-32
    double sha = 0;     // SHA-256
    double append = 0;  // the archive write (and deflate, for a compressed entry)
    std::uint64_t entries = 0;
    std::uint64_t bytes = 0;
    std::uint64_t bigEntries = 0;  // of 1 MiB or more
    std::uint64_t bigBytes = 0;
    // captureDbSet: the second pass that re-reads and re-hashes every
    // member, and fingerprints the set again.
    double dbSecondPass = 0;
    // ArchiveUpdater::commit.
    double commitBarriers = 0;         // both barriers (fsync)
    double commitCentralDirectory = 0; // manifest, central directory, EOCD
    double commitVerify = 0;           // verifyArchiveTail
};

// Null everywhere but in the bench.
inline BackupStepTimes *backupStepTimesForBench = nullptr;

using BenchClock = std::chrono::steady_clock;

// A start time worth keeping only when the bench is listening.
inline BenchClock::time_point benchStart()
{
    return backupStepTimesForBench != nullptr ? BenchClock::now() : BenchClock::time_point{};
}

inline void benchAdd(double BackupStepTimes::*field, BenchClock::time_point since)
{
    if (backupStepTimesForBench != nullptr) {
        backupStepTimesForBench->*field += std::chrono::duration<double>(BenchClock::now() - since).count();
    }
}

}  // namespace seabass::infrastructure::stick_backup
