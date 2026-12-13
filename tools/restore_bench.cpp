// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Standalone benchmark for issue #341: where does restoring a full stick
// backup ZIP spend its time, compared with a plain copy of the same files?
//
// It does not change the restore. It drives the project's own pieces
// (Zip64Reader::readEntry, PosixArchiveFile, Sha256, zlib crc32) in the same
// per-file pattern as writeEntry() in restore_stick_backup.cpp (temp file,
// truncate, read + inflate, CRC32, SHA-256, write, fsync, utime, rename;
// directories fsynced once at the end) and times every step.
//
//   restore_bench restore <zip> <target-dir> [chunk-bytes]
//       The restore pattern, with the time split per step.
//   restore_bench copy <zip> <unpacked-tree> <target-dir>
//       The native baseline: the files of an unzipped tree, in the same
//       order, with the same write / fsync / rename pattern, no inflate and
//       no hashing.
//   restore_bench scale <zip> <threads>
//       Read + inflate + CRC32 only, entries spread over N threads: how far
//       inflate scales (nothing is written).
//   restore_bench sha
//       Throughput of the project's Sha256 and of zlib's crc32 on a memory
//       buffer.
//
// What-if switches for the estimate (environment, off normally): RB_NO_SHA=1
// skips the SHA-256, RB_NO_FSYNC=1 skips the per-file fsync.
//
// The source is made cold as far as that works without root: the ZIP (or the
// unpacked files) get posix_fadvise(DONTNEED) before the run. Output is one
// "key=value" line per figure, for tools/restore-bench.sh.
//
// SAFETY: the zip and the unpacked tree are only read. The target directory
// is the only place written to.

#include "infrastructure/hashing/background_checksum.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

#include <zlib.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace seabass::infrastructure;
using namespace seabass::infrastructure::stick_backup;
using Clock = std::chrono::steady_clock;

namespace
{

// What-if switches for the estimate, off in every normal run: skip the
// SHA-256 (what an infinitely fast hash would leave) or the per-file fsync.
const bool noSha = std::getenv("RB_NO_SHA") != nullptr;
const bool noFsync = std::getenv("RB_NO_FSYNC") != nullptr;
// RB_OLD=1: the restore as it was before #341 (CRC-32 and the plain SHA-256
// on the writing thread). Without it: what writeEntry does now (both on a
// second thread, SHA-256 with the CPU's instructions where there are any).
const bool oldRestore = std::getenv("RB_OLD") != nullptr;

double since(Clock::time_point t0)
{
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

struct Steps
{
    double read = 0, inflate = 0, crc = 0, sha = 0, write = 0, fsync = 0, rename = 0, mkdir = 0, dirsync = 0;
};

// Reads through PosixArchiveFile and counts the time spent in readAt().
class TimedReadFile final : public ArchiveFile
{
public:
    explicit TimedReadFile(const fs::path &p) : m_inner(p, PosixArchiveFile::OpenMode::ReadOnly) {}
    std::uint64_t size() const override { return m_inner.size(); }
    void append(std::span<const std::byte>) override { throw ArchiveIoError("read-only"); }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        const auto t0 = Clock::now();
        m_inner.readAt(offset, out);
        m_readSeconds += since(t0);
    }
    void truncate(std::uint64_t) override { throw ArchiveIoError("read-only"); }
    void barrier() override {}
    double readSeconds() const { return m_readSeconds; }

private:
    PosixArchiveFile m_inner;
    mutable double m_readSeconds = 0;
};

void dropCache(const fs::path &p)
{
    const int fd = ::open(p.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(fd);
    }
}

struct Job
{
    std::size_t index;
    std::string path;  // archive-relative
    std::uint64_t size;
    std::int64_t mtime;
};

// The files of the archive in archive order, described by the manifest (as
// restore does: an entry with no manifest row is not restored).
std::vector<Job> jobsOf(const Zip64Reader &reader)
{
    const auto manifestIndex = reader.findEntry(ManifestEntryName);
    if (!manifestIndex) {
        std::cerr << "no manifest in the archive\n";
        std::exit(2);
    }
    const auto manifest = BackupManifest::parse(reader.readEntryToString(*manifestIndex));
    if (!manifest) {
        std::cerr << "manifest does not parse\n";
        std::exit(2);
    }
    std::set<std::string> described;
    for (const ManifestRow &row : manifest->rows) {
        if (row.kind == ManifestRow::Kind::File) {
            described.insert(row.path);
        }
    }
    std::vector<Job> jobs;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &e = reader.entries()[i];
        if (e.isDirectory || e.name == ManifestEntryName || !described.count(e.name)) {
            continue;
        }
        jobs.push_back({i, e.name, e.size, e.mtimeUnix});
    }
    return jobs;
}

void report(const char *mode, std::uint64_t bytes, std::size_t files, double wall, const Steps &s)
{
    std::printf("mode=%s\nbytes=%llu\nfiles=%zu\nwall=%.3f\nmbps=%.1f\n", mode, static_cast<unsigned long long>(bytes),
                files, wall, bytes / wall / 1e6);
    std::printf("t_read=%.3f\nt_inflate=%.3f\nt_crc=%.3f\nt_sha=%.3f\nt_write=%.3f\nt_fsync=%.3f\nt_rename=%.3f\n"
                "t_mkdir=%.3f\nt_dirsync=%.3f\n",
                s.read, s.inflate, s.crc, s.sha, s.write, s.fsync, s.rename, s.mkdir, s.dirsync);
}

void fsyncDir(const fs::path &dir)
{
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

int runRestore(const fs::path &zip, const fs::path &target, std::size_t chunk)
{
    dropCache(zip);
    TimedReadFile file(zip);
    const Zip64Reader reader = Zip64Reader::open(file);
    const std::vector<Job> jobs = jobsOf(reader);
    dropCache(zip);  // the manifest read pulled a little in
    Steps s;
    std::set<fs::path> dirs;
    std::uint64_t total = 0;
    const auto wall0 = Clock::now();
    for (const Job &job : jobs) {
        const fs::path destination = target / job.path;
        fs::path temp = destination;
        temp += ".seabass-restore-tmp";
        auto t = Clock::now();
        std::error_code ec;
        fs::create_directories(destination.parent_path(), ec);
        fs::remove(temp, ec);
        s.mkdir += since(t);
        {
            PosixArchiveFile out(temp, PosixArchiveFile::OpenMode::ReadWrite);
            out.truncate(0);
            std::uint32_t crc = 0;
            seabass::infrastructure::hashing::Sha256 hasher(oldRestore
                                                                ? seabass::infrastructure::hashing::Sha256::Implementation::Scalar
                                                                : seabass::infrastructure::hashing::Sha256::Implementation::Automatic);
            seabass::infrastructure::hashing::BackgroundChecksum background;
            std::uint64_t written = 0;
            double sink = 0, sinkWrite = 0, sinkCrc = 0, sinkSha = 0;
            const double read0 = file.readSeconds();
            t = Clock::now();
            reader.readEntry(
                job.index,
                [&](std::span<const std::byte> piece) {
                    const auto a = Clock::now();
                    if (!oldRestore) {
                        background.feed(piece);
                    }
                    out.append(piece);
                    const auto b = Clock::now();
                    if (oldRestore) {
                        crc = static_cast<std::uint32_t>(::crc32(crc, reinterpret_cast<const Bytef *>(piece.data()),
                                                                 static_cast<uInt>(piece.size())));
                    }
                    const auto c = Clock::now();
                    if (oldRestore && !noSha) {
                        hasher.update(piece);
                    }
                    const auto d = Clock::now();
                    written += piece.size();
                    sinkWrite += std::chrono::duration<double>(b - a).count();
                    sinkCrc += std::chrono::duration<double>(c - b).count();
                    sinkSha += std::chrono::duration<double>(d - c).count();
                    sink += std::chrono::duration<double>(d - a).count();
                },
                chunk);
            const double entryWall = since(t);
            const double entryRead = file.readSeconds() - read0;
            s.read += entryRead;
            s.inflate += entryWall - entryRead - sink;
            s.write += sinkWrite;
            s.crc += sinkCrc;
            s.sha += sinkSha;
            if (oldRestore) {
                hasher.finish();
            } else {
                // The wait for the hashing thread to catch up counts as SHA-256.
                const auto w = Clock::now();
                crc = background.finish().crc32;
                s.sha += since(w);
            }
            if (written != job.size || crc == 0xdeadbeef) {
                std::cerr << "size mismatch for " << job.path << "\n";
            }
            t = Clock::now();
            if (!noFsync) {
                out.barrier();
            }
            s.fsync += since(t);
        }
        t = Clock::now();
        struct timespec times[2];
        times[0].tv_sec = times[1].tv_sec = job.mtime;
        times[0].tv_nsec = times[1].tv_nsec = 0;
        ::utimensat(AT_FDCWD, temp.c_str(), times, 0);
        fs::rename(temp, destination, ec);
        s.rename += since(t);
        dirs.insert(destination.parent_path());
        total += job.size;
    }
    const auto t = Clock::now();
    for (const fs::path &d : dirs) {
        fsyncDir(d);
    }
    s.dirsync += since(t);
    report("restore", total, jobs.size(), since(wall0), s);
    return 0;
}

int runCopy(const fs::path &zip, const fs::path &tree, const fs::path &target)
{
    TimedReadFile file(zip);
    const Zip64Reader reader = Zip64Reader::open(file);
    const std::vector<Job> jobs = jobsOf(reader);
    for (const Job &job : jobs) {
        dropCache(tree / job.path);
    }
    Steps s;
    std::set<fs::path> dirs;
    std::uint64_t total = 0;
    std::vector<char> buffer(1u << 20);
    const auto wall0 = Clock::now();
    for (const Job &job : jobs) {
        const fs::path destination = target / job.path;
        fs::path temp = destination;
        temp += ".seabass-restore-tmp";
        auto t = Clock::now();
        std::error_code ec;
        fs::create_directories(destination.parent_path(), ec);
        fs::remove(temp, ec);
        s.mkdir += since(t);
        {
            const int in = ::open((tree / job.path).c_str(), O_RDONLY);
            if (in < 0) {
                std::cerr << "cannot open " << (tree / job.path) << "\n";
                return 3;
            }
            PosixArchiveFile out(temp, PosixArchiveFile::OpenMode::ReadWrite);
            out.truncate(0);
            for (;;) {
                t = Clock::now();
                const ssize_t got = ::read(in, buffer.data(), buffer.size());
                s.read += since(t);
                if (got <= 0) {
                    break;
                }
                t = Clock::now();
                out.append(std::as_bytes(std::span(buffer.data(), static_cast<std::size_t>(got))));
                s.write += since(t);
                total += static_cast<std::uint64_t>(got);
            }
            ::close(in);
            t = Clock::now();
            if (!noFsync) {
                out.barrier();
            }
            s.fsync += since(t);
        }
        t = Clock::now();
        struct timespec times[2];
        times[0].tv_sec = times[1].tv_sec = job.mtime;
        times[0].tv_nsec = times[1].tv_nsec = 0;
        ::utimensat(AT_FDCWD, temp.c_str(), times, 0);
        fs::rename(temp, destination, ec);
        s.rename += since(t);
        dirs.insert(destination.parent_path());
    }
    const auto t = Clock::now();
    for (const fs::path &d : dirs) {
        fsyncDir(d);
    }
    s.dirsync += since(t);
    report("copy", total, jobs.size(), since(wall0), s);
    return 0;
}

int runScale(const fs::path &zip, int threads)
{
    dropCache(zip);
    PosixArchiveFile file(zip, PosixArchiveFile::OpenMode::ReadOnly);
    const Zip64Reader reader = Zip64Reader::open(file);
    const std::vector<Job> jobs = jobsOf(reader);
    dropCache(zip);
    std::atomic<std::size_t> next{0};
    std::atomic<std::uint64_t> bytes{0};
    const auto t0 = Clock::now();
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back([&] {
            for (std::size_t n; (n = next.fetch_add(1)) < jobs.size();) {
                std::uint32_t crc = 0;
                reader.readEntry(jobs[n].index, [&](std::span<const std::byte> piece) {
                    crc = static_cast<std::uint32_t>(::crc32(crc, reinterpret_cast<const Bytef *>(piece.data()),
                                                             static_cast<uInt>(piece.size())));
                    bytes += piece.size();
                });
            }
        });
    }
    for (auto &th : pool) {
        th.join();
    }
    const double wall = since(t0);
    std::printf("mode=scale\nthreads=%d\nbytes=%llu\nwall=%.3f\nmbps=%.1f\n", threads,
                static_cast<unsigned long long>(bytes.load()), wall, bytes / wall / 1e6);
    return 0;
}

int runSha()
{
    std::vector<std::byte> buf(1u << 20);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<std::byte>((i * 2654435761u) >> 13);
    }
    const int rounds = 1024;
    auto t = Clock::now();
    seabass::infrastructure::hashing::Sha256 h;
    for (int i = 0; i < rounds; ++i) {
        h.update(buf);
    }
    h.finish();
    std::printf("sha256_mbps=%.1f\n", rounds * 1.048576 / since(t));
    t = Clock::now();
    std::uint32_t crc = 0;
    for (int i = 0; i < rounds; ++i) {
        crc = static_cast<std::uint32_t>(::crc32(crc, reinterpret_cast<const Bytef *>(buf.data()), buf.size()));
    }
    std::printf("crc32_mbps=%.1f (crc %08x)\n", rounds * 1.048576 / since(t), crc);
    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    try {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "restore" && argc >= 4) {
            return runRestore(argv[2], argv[3], argc > 4 ? std::strtoull(argv[4], nullptr, 10) : (1u << 20));
        }
        if (mode == "copy" && argc == 5) {
            return runCopy(argv[2], argv[3], argv[4]);
        }
        if (mode == "scale" && argc == 4) {
            return runScale(argv[2], std::atoi(argv[3]));
        }
        if (mode == "sha") {
            return runSha();
        }
    } catch (const std::exception &e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "usage: restore_bench restore <zip> <target> [chunk] | copy <zip> <tree> <target> | scale <zip> <n> | sha\n";
    return 64;
}
