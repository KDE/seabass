// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "write_probe.hpp"
#include "run_progress.hpp"
#include "utf8_path.hpp"
#include "disk_space.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace storageprobe
{

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace
{

double elapsedMs(Clock::time_point since)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
}

double median(std::vector<double> values)
{
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// A file opened for writing with a real fsync, which std::ofstream cannot
// do; a write test that never reaches the flash measures the page cache.
class SyncedFile
{
public:
    SyncedFile(const fs::path &path, bool truncate)
    {
#if defined(_WIN32)
        m_handle = CreateFileW(path.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               truncate ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        m_fd = ::open(path.c_str(), O_RDWR | O_CREAT | (truncate ? O_TRUNC : 0), 0644);
#endif
    }
    ~SyncedFile() { close(); }
    SyncedFile(const SyncedFile &) = delete;
    SyncedFile &operator=(const SyncedFile &) = delete;

    bool ok() const
    {
#if defined(_WIN32)
        return m_handle != INVALID_HANDLE_VALUE;
#else
        return m_fd >= 0;
#endif
    }

    bool writeAt(std::uint64_t offset, const char *data, std::uint64_t bytes)
    {
#if defined(_WIN32)
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xffffffffu);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD written = 0;
        return WriteFile(m_handle, data, static_cast<DWORD>(bytes), &written, &ov) && written == bytes;
#else
        return ::pwrite(m_fd, data, bytes, static_cast<off_t>(offset)) == static_cast<ssize_t>(bytes);
#endif
    }

    bool sync()
    {
#if defined(_WIN32)
        return FlushFileBuffers(m_handle) != 0;
#else
        return ::fsync(m_fd) == 0;
#endif
    }

    void close()
    {
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
        }
#else
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
#endif
    }

private:
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_fd = -1;
#endif
};

// Removes the scratch folder; best-effort, since it runs on every exit
// path including the one where something already went wrong.
struct ScratchFolder
{
    fs::path path;
    bool keep = false;  // set once a run asked to keep its files has completed
    explicit ScratchFolder(fs::path p) : path(std::move(p)) {}
    ~ScratchFolder()
    {
        if (keep) {
            return;
        }
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

}  // namespace

void WriteProbe::removeScratch(const std::string &root, const std::string &scratchFolderName)
{
    std::error_code ec;
    fs::remove_all(pathFromUtf8(root) / pathFromUtf8(scratchFolderName), ec);
}

WriteMeasurement WriteProbe::run(const std::string &rootPath, const CancelCheck &cancelled,
                                 const WriteProbeOptions &options, ScratchFiles *keep)
{
    if (rootPath.empty()) {
        throw std::runtime_error("no drive root to write to");
    }
    fs::path root = pathFromUtf8(rootPath);
    std::error_code ec;
    // fs::space() alone does not refuse a missing root on Windows: unlike
    // Linux's statvfs (ENOENT for a path that does not exist),
    // GetDiskFreeSpaceExW resolves whatever volume a path's drive letter
    // names and reports its free space with no regard for whether the
    // exact leaf directory is there. A path under a real, mounted drive
    // but a directory that was never created (case 5's "does-not-exist")
    // read back the real volume's free space, ec clear, and this went on
    // to create the missing directory itself via create_directories()
    // below rather than refusing it -- confirmed directly: fs::space() on
    // a nonexistent path here returns ec=0 and the volume's real
    // available bytes.
    if (!fs::exists(root, ec)) {
        throw std::runtime_error("no such drive or folder: " + rootPath);
    }
    ec.clear();
    auto space = storageprobe::diskSpace(root, ec);
    if (ec) {
        throw std::runtime_error("cannot read free space on " + rootPath + ": " + ec.message());
    }
    if (space.available < options.minimumFreeBytes) {
        throw std::runtime_error("not enough free space on the drive; not writing a test onto it");
    }

    fs::path scratch = root / pathFromUtf8(options.scratchFolderName);
    fs::remove_all(scratch, ec);  // a crashed earlier run
    ec.clear();
    fs::create_directories(scratch, ec);
    if (ec) {
        throw std::runtime_error("cannot create " + utf8FromPath(scratch) + ": " + ec.message());
    }
    ScratchFolder cleanup(scratch);
    ScratchFiles files;
    files.folder = utf8FromPath(scratch);

    WriteMeasurement m;
    std::mt19937_64 rng(0x5EABA55u);

    constexpr std::uint64_t kMiB = 1024 * 1024;
    const auto mebibytes = [](std::uint64_t bytes) { return (bytes + kMiB - 1) / kMiB; };
    RunProgress progress(options.onProgress,
                         static_cast<std::uint64_t>(std::max(options.streamingFiles, 0)) * mebibytes(options.streamingBytesPerFile)
                             + static_cast<std::uint64_t>(std::max(options.smallFiles, 0))
                             + mebibytes(options.inPlaceFileBytes)
                             + static_cast<std::uint64_t>(std::max(options.inPlaceUpdates, 0)));

    // Streaming: a library export copying audio.
    {
        std::vector<char> chunk(1024 * 1024);
        std::uniform_int_distribution<int> byte(0, 255);
        for (auto &c : chunk) {
            c = static_cast<char>(byte(rng));  // not all zeros: some controllers compress those
        }
        std::uint64_t total = 0;
        progress.begin(ProbeStep::StreamingWrite);
        auto start = Clock::now();
        for (int i = 0; i < options.streamingFiles; ++i) {
            if (cancelled()) {
                throw Cancelled();
            }
            fs::path path = scratch / ("stream-" + std::to_string(i) + ".bin");
            SyncedFile file(path, true);
            if (!file.ok()) {
                throw std::runtime_error("cannot create a file in " + utf8FromPath(scratch));
            }
            files.streamFiles.push_back(utf8FromPath(path));
            for (std::uint64_t offset = 0; offset < options.streamingBytesPerFile; offset += chunk.size()) {
                if (cancelled()) {
                    throw Cancelled();  // per MiB, so a cancel never waits on a whole file
                }
                std::uint64_t bytes = std::min<std::uint64_t>(chunk.size(), options.streamingBytesPerFile - offset);
                if (!file.writeAt(offset, chunk.data(), bytes)) {
                    throw std::runtime_error("write failed in " + utf8FromPath(scratch));
                }
                total += bytes;
                progress.advance();
            }
            file.sync();
        }
        double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        m.streamingWriteBytesPerSecond = seconds > 0.0 ? static_cast<double>(total) / seconds : 0.0;
        m.bytesWritten += total;
    }

    // Small files: analysis files rewritten on save, created on export.
    {
        std::vector<char> payload(options.smallFileBytes, 'a');
        std::vector<double> latencies;
        progress.begin(ProbeStep::SmallFileWrites);
        auto groupStart = Clock::now();
        for (int i = 0; i < options.smallFiles; ++i) {
            if ((i & 0xf) == 0) {
                if (cancelled()) {
                    throw Cancelled();
                }
            }
            fs::path path = scratch / ("small-" + std::to_string(i) + ".dat");
            auto start = Clock::now();
            SyncedFile file(path, true);
            if (file.ok() && file.writeAt(0, payload.data(), payload.size())) {
                file.sync();
                file.close();
                latencies.push_back(elapsedMs(start));
                m.bytesWritten += payload.size();
                files.smallFiles.push_back(utf8FromPath(path));
            }
            progress.advance();
        }
        double seconds = std::chrono::duration<double>(Clock::now() - groupStart).count();
        m.smallFilesWritten = static_cast<int>(latencies.size());
        m.smallFileWriteMedianMs = median(latencies);
        m.smallFileWritesPerSecond = (seconds > 0.0 && !latencies.empty()) ? latencies.size() / seconds : 0.0;
    }

    // In place: a database page updated on save.
    {
        fs::path target = scratch / "inplace.db";
        progress.begin(ProbeStep::InPlaceUpdates);
        {
            std::vector<char> fill(1024 * 1024, 'b');
            SyncedFile file(target, true);
            if (!file.ok()) {
                throw std::runtime_error("cannot create a file in " + utf8FromPath(scratch));
            }
            for (std::uint64_t offset = 0; offset < options.inPlaceFileBytes; offset += fill.size()) {
                file.writeAt(offset, fill.data(), std::min<std::uint64_t>(fill.size(), options.inPlaceFileBytes - offset));
                progress.advance();
            }
            file.sync();
            m.bytesWritten += options.inPlaceFileBytes;
        }
        std::vector<char> page(4096, 'c');
        std::uniform_int_distribution<std::uint64_t> slot(0, options.inPlaceFileBytes / page.size() - 1);
        std::vector<double> latencies;
        const std::uint64_t endOfUpdates = progress.done() + static_cast<std::uint64_t>(std::max(options.inPlaceUpdates, 0));
        SyncedFile file(target, false);
        if (file.ok()) {
            for (int i = 0; i < options.inPlaceUpdates; ++i) {
                if ((i & 0xf) == 0) {
                    if (cancelled()) {
                        throw Cancelled();
                    }
                }
                std::uint64_t offset = slot(rng) * page.size();
                auto start = Clock::now();
                if (file.writeAt(offset, page.data(), page.size()) && file.sync()) {
                    latencies.push_back(elapsedMs(start));
                    m.bytesWritten += page.size();
                }
                progress.advance();
            }
        }
        // An in-place file that would not open did no updates; its units
        // are over all the same.
        progress.advanceTo(endOfUpdates);
        m.inPlaceUpdates = static_cast<int>(latencies.size());
        m.inPlaceUpdateMedianMs = median(latencies);
    }

    if (keep != nullptr) {
        *keep = files;
        cleanup.keep = true;
    }
    return m;
}

}  // namespace storageprobe
