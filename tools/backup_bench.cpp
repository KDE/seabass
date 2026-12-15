// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Standalone benchmark for a full stick backup: where does
// BackupStick::execute spend its time, and how much faster is a change to it?
//
// Unlike tools/restore_bench.cpp, which copies the restore's pattern, this
// drives the real BackupStick::execute. The per-step figures come from the
// hooks in infrastructure/stick_backup/backup_bench_hooks.hpp, the per-phase
// split from BackupStickOptions::onProgress.
//
//   backup_bench backup <stick-root> <archive.zip>
//       One backup run: a first, full one when the archive is not there,
//       an incremental one when it is. The stick's files are
//       posix_fadvise(DONTNEED)'d first.
//   backup_bench touch <stick-root> <percent>
//       Makes the next run incremental: moves the modification time of
//       every database (*.db and its sidecars) and of <percent> of the
//       other files 4 seconds on, so the stat diff reads them again.
//   backup_bench fill <stick-root> <megabytes>
//       Adds files of 8 MiB with incompressible content under
//       Contents/backup-bench/, standing in for the music a library copy
//       without audio leaves out.
//   backup_bench smoke <stick-root> <archive-dir>
//       A full and an incremental run, failing unless both complete.
//
// BB_OLD=1 runs the old backup code, by setOldBackupPath(true): every
// speedup keeps the code it replaces behind oldBackupPath(), so the same
// binary measures before and after (see backup_bench_hooks.hpp).
//
// Output is one "key=value" line per figure, for tools/backup-bench.sh:
//   wall            the whole of execute()
//   t_open          lock, open the archive and its journal (up to Scanning)
//   t_scan          the stat walk, the plan, the journal (up to Reading)
//   t_files         the per-file loop (Reading)
//   t_db            captureDbSet (Database)
//   t_commit        commit(), i.e. barrier, central directory, barrier,
//                   verifyArchiveTail, and the reopen after it
//   files_* db_*    within t_files and t_db: read, crc, sha, append
//   db_second       within t_db: the second pass (re-read, re-hash)
//   commit_*        within t_commit: barriers, cd, verify
//
// SAFETY: the stick root is only read, except by "touch" and "fill", which
// tools/backup-bench.sh points at its own copy on a loop-mounted image. The
// archive path is the only other place written to. Never point this at a
// real stick.

#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_bench_hooks.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using Clock = std::chrono::steady_clock;

namespace
{

double since(Clock::time_point t0)
{
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

void dropCache(const fs::path &p)
{
    const int fd = ::open(p.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(fd);
    }
}

std::vector<fs::path> filesUnder(const fs::path &root)
{
    std::vector<fs::path> files;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

const char *statusName(BackupOutcomeStatus status)
{
    switch (status) {
    case BackupOutcomeStatus::Complete:
        return "complete";
    case BackupOutcomeStatus::NothingToDo:
        return "nothing-to-do";
    case BackupOutcomeStatus::Cancelled:
        return "cancelled";
    case BackupOutcomeStatus::KeptPartial:
        return "kept-partial";
    case BackupOutcomeStatus::Discarded:
        return "discarded";
    case BackupOutcomeStatus::ConflictAborted:
        return "conflict";
    case BackupOutcomeStatus::DbTooLarge:
        return "db-too-large";
    case BackupOutcomeStatus::DbUnstable:
        return "db-unstable";
    case BackupOutcomeStatus::Failed:
        return "failed";
    }
    return "?";
}

struct RunResult
{
    BackupStickOutcome outcome;
    bool full = false;
};

RunResult runBackup(const fs::path &stick, const fs::path &archive, bool print)
{
    setOldBackupPath(std::getenv("BB_OLD") != nullptr);
    for (const fs::path &file : filesUnder(stick)) {
        dropCache(file);
    }
    RunResult result;
    result.full = !fs::exists(archive);

    BackupStepTimes times;
    backupStepTimesForBench = &times;
    // The figures and the clock at each phase's start; a phase that does not
    // happen (no database to capture) is left out.
    using Phase = BackupProgress::Phase;
    std::map<Phase, std::pair<double, BackupStepTimes>> phaseStart;
    std::vector<Phase> order;
    const auto wall0 = Clock::now();
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid-backup-bench";  // not a fallback id, so the incremental run knows the archive
    options.stickLabel = "BENCH";
    options.onProgress = [&](const BackupProgress &progress) {
        if (!order.empty() && order.back() == progress.phase) {
            return;
        }
        order.push_back(progress.phase);
        phaseStart[progress.phase] = {since(wall0), times};
    };
    result.outcome = BackupStick::execute(options);
    const double wall = since(wall0);
    backupStepTimesForBench = nullptr;
    if (!print) {
        return result;
    }

    // Each phase runs from its start to the next one's; Writing and
    // Verifying are reported back to back around commit() and count as one.
    std::erase(order, Phase::Writing);
    const auto endOf = [&](std::size_t i) {
        return i + 1 < order.size() ? phaseStart[order[i + 1]] : std::pair<double, BackupStepTimes>{wall, times};
    };
    const auto span = [&](Phase phase) -> std::pair<double, BackupStepTimes> {
        for (std::size_t i = 0; i < order.size(); ++i) {
            if (order[i] == phase) {
                const auto &[t0, s0] = phaseStart[phase];
                const auto [t1, s1] = endOf(i);
                BackupStepTimes d;
                d.read = s1.read - s0.read;
                d.crc = s1.crc - s0.crc;
                d.sha = s1.sha - s0.sha;
                d.append = s1.append - s0.append;
                d.dbSecondPass = s1.dbSecondPass - s0.dbSecondPass;
                d.entries = s1.entries - s0.entries;
                d.bytes = s1.bytes - s0.bytes;
                return {t1 - t0, d};
            }
        }
        return {0.0, BackupStepTimes{}};
    };
    const double open = order.empty() ? wall : phaseStart[order.front()].first;
    const auto [scan, scanSteps] = span(Phase::Scanning);
    const auto [files, fileSteps] = span(Phase::Reading);
    const auto [db, dbSteps] = span(Phase::Database);
    const auto [commit, commitSteps] = span(Phase::Verifying);
    const BackupStickOutcome &o = result.outcome;
    std::printf("run=%s\nold=%d\nstatus=%s\nadded=%zu\nchanged=%zu\ncarried=%zu\n", result.full ? "full" : "incremental",
                oldBackupPath() ? 1 : 0, statusName(o.status), o.added, o.changed, o.carried);
    std::printf("entries=%llu\nbytes=%llu\nbig_entries=%llu\nbig_bytes=%llu\narchive_bytes=%llu\n",
                static_cast<unsigned long long>(times.entries), static_cast<unsigned long long>(times.bytes),
                static_cast<unsigned long long>(times.bigEntries), static_cast<unsigned long long>(times.bigBytes),
                static_cast<unsigned long long>(o.archiveBytes));
    std::printf("wall=%.3f\nmbps=%.1f\nt_open=%.3f\nt_scan=%.3f\nt_files=%.3f\nt_db=%.3f\nt_commit=%.3f\n", wall,
                times.bytes / wall / 1e6, open, scan, files, db, commit);
    std::printf("files_read=%.3f\nfiles_crc=%.3f\nfiles_sha=%.3f\nfiles_append=%.3f\n", fileSteps.read, fileSteps.crc,
                fileSteps.sha, fileSteps.append);
    std::printf("db_read=%.3f\ndb_crc=%.3f\ndb_sha=%.3f\ndb_append=%.3f\ndb_second=%.3f\n", dbSteps.read, dbSteps.crc,
                dbSteps.sha, dbSteps.append, dbSteps.dbSecondPass);
    std::printf("commit_barriers=%.3f\ncommit_cd=%.3f\ncommit_verify=%.3f\n", times.commitBarriers,
                times.commitCentralDirectory, times.commitVerify);
    if (!o.message.empty()) {
        std::printf("message=%s\n", o.message.c_str());
    }
    (void)scanSteps;
    (void)commitSteps;
    return result;
}

int runTouch(const fs::path &stick, int percent)
{
    const std::vector<fs::path> files = filesUnder(stick);
    const auto isDatabase = [](const fs::path &p) {
        const std::string name = seabass::pathToUtf8(p.filename());
        return name.ends_with(".db") || name.ends_with(".db-journal") || name.ends_with(".db-wal")
               || name.ends_with(".db-shm");
    };
    // Every n-th of the others, spread over the whole tree.
    const std::size_t every = percent <= 0 ? 0 : std::max<std::size_t>(1, 100 / static_cast<std::size_t>(percent));
    std::size_t others = 0, touched = 0;
    for (const fs::path &file : files) {
        const bool pick = isDatabase(file) || (every != 0 && others++ % every == 0);
        if (!pick) {
            continue;
        }
        std::error_code ec;
        const auto mtime = fs::last_write_time(file, ec);
        if (!ec) {
            fs::last_write_time(file, mtime + std::chrono::seconds(4), ec);
        }
        if (ec) {
            std::cerr << "cannot touch " << file << ": " << ec.message() << "\n";
            return 3;
        }
        ++touched;
    }
    std::printf("touched=%zu\n", touched);
    return 0;
}

int runFill(const fs::path &stick, std::uint64_t megabytes)
{
    const fs::path dir = stick / "Contents" / "backup-bench";
    fs::create_directories(dir);
    constexpr std::size_t FileBytes = 8u << 20;
    std::vector<std::uint64_t> buffer(FileBytes / sizeof(std::uint64_t));
    std::uint64_t state = 0x9e3779b97f4a7c15ull;
    const std::uint64_t count = (megabytes + 7) / 8;
    for (std::uint64_t n = 0; n < count; ++n) {
        for (auto &word : buffer) {  // xorshift64: incompressible, like audio
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            word = state;
        }
        char name[32];
        std::snprintf(name, sizeof name, "fill%05llu.bin", static_cast<unsigned long long>(n));
        std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(FileBytes));
        if (!out) {
            std::cerr << "cannot write " << (dir / name) << "\n";
            return 3;
        }
    }
    std::printf("filled=%llu\n", static_cast<unsigned long long>(count));
    return 0;
}

// A full and an incremental run of a small tree, for a quick "does it still
// work" after a change to the backup path.
int runSmoke(const fs::path &stick, const fs::path &archiveDir)
{
    fs::create_directories(archiveDir);
    const fs::path archive = archiveDir / "BENCH.zip";
    fs::remove(archive);
    fs::remove(BackupStick::journalPathFor(archive));
    const RunResult full = runBackup(stick, archive, true);
    if (full.outcome.status != BackupOutcomeStatus::Complete) {
        std::cerr << "full run did not complete: " << full.outcome.message << "\n";
        return 1;
    }
    if (const int rc = runTouch(stick, 10); rc != 0) {
        return rc;
    }
    const RunResult again = runBackup(stick, archive, true);
    if (again.outcome.status != BackupOutcomeStatus::Complete || again.outcome.changed == 0) {
        std::cerr << "incremental run did not complete: " << again.outcome.message << "\n";
        return 1;
    }
    const VerifyOutcome verified = BackupStick::verify(archive);
    if (!verified.ok) {
        std::cerr << "archive does not verify: " << verified.error << "\n";
        return 1;
    }
    std::printf("smoke=ok\n");
    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    try {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "backup" && argc == 4) {
            const RunResult r = runBackup(argv[2], argv[3], true);
            const auto s = r.outcome.status;
            return s == BackupOutcomeStatus::Complete || s == BackupOutcomeStatus::NothingToDo ? 0 : 1;
        }
        if (mode == "touch" && argc == 4) {
            return runTouch(argv[2], std::atoi(argv[3]));
        }
        if (mode == "fill" && argc == 4) {
            return runFill(argv[2], std::strtoull(argv[3], nullptr, 10));
        }
        if (mode == "smoke" && argc == 4) {
            return runSmoke(argv[2], argv[3]);
        }
    } catch (const std::exception &e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "usage: backup_bench backup <stick> <archive> | touch <stick> <percent> | fill <stick> <mb>"
                 " | smoke <stick> <archive-dir>\n";
    return 64;
}
