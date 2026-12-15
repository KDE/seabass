// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/hashing/background_checksum.hpp"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <new>
#include <system_error>

namespace seabass::infrastructure::hashing
{

namespace
{

std::mutex processHookMutex;
std::function<void(std::uint64_t)> processHookForTesting;
// Spares the mutex for every chunk when no test has set a hook.
std::atomic<bool> processHookSet{false};
std::atomic<int> liveThreads{0};
std::atomic<std::size_t> largestBuffer{0};

std::function<void(std::uint64_t)> currentProcessHook()
{
    if (!processHookSet.load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard lock(processHookMutex);
    return processHookForTesting;
}

void noteBufferCapacity(std::size_t capacity)
{
    std::size_t seen = largestBuffer.load(std::memory_order_relaxed);
    while (capacity > seen && !largestBuffer.compare_exchange_weak(seen, capacity, std::memory_order_relaxed)) {
    }
}

}  // namespace

std::uint32_t crc32Update(std::uint32_t crc, std::span<const std::byte> bytes)
{
    const auto *p = reinterpret_cast<const Bytef *>(bytes.data());
    std::size_t remaining = bytes.size();
    while (remaining > 0) {
        const uInt piece = static_cast<uInt>(std::min<std::size_t>(remaining, 1u << 30));
        crc = static_cast<std::uint32_t>(::crc32(crc, p, piece));
        p += piece;
        remaining -= piece;
    }
    return crc;
}

void BackgroundChecksum::setProcessHookForTesting(std::function<void(std::uint64_t)> hook)
{
    std::lock_guard lock(processHookMutex);
    processHookSet.store(static_cast<bool>(hook), std::memory_order_release);
    processHookForTesting = std::move(hook);
}

int BackgroundChecksum::liveThreadsForTesting()
{
    return liveThreads.load();
}

std::size_t BackgroundChecksum::largestBufferForTesting()
{
    return largestBuffer.load();
}

void BackgroundChecksum::resetLargestBufferForTesting()
{
    largestBuffer.store(0);
}

BackgroundChecksum::BackgroundChecksum(std::size_t maxQueuedBytes, Sha256::Implementation implementation, bool useThread)
    : m_maxQueuedBytes(std::max<std::size_t>(maxQueuedBytes, 1)), m_sha(implementation)
{
    if (useThread) {
        startThread();
    }
}

BackgroundChecksum::BackgroundChecksum(std::uint32_t crcSoFar, const Sha256 &shaSoFar, std::uint64_t bytesSoFar,
                                       std::size_t maxQueuedBytes)
    : m_maxQueuedBytes(std::max<std::size_t>(maxQueuedBytes, 1)), m_sha(shaSoFar)
{
    m_sums.crc32 = crcSoFar;
    m_sums.bytes = bytesSoFar;
    startThread();
}

void BackgroundChecksum::startThread()
{
    try {
        m_thread = std::thread([this] { run(); });
        ++liveThreads;
    } catch (const std::system_error &) {
        // No thread to be had: feed() hashes inline.
    }
}

BackgroundChecksum::~BackgroundChecksum()
{
    stopThread();
}

void BackgroundChecksum::stopThread()
{
    if (!m_thread.joinable()) {
        return;
    }
    {
        std::lock_guard lock(m_mutex);
        m_abort = true;
    }
    m_hasWork.notify_all();
    m_thread.join();
    --liveThreads;
}

void BackgroundChecksum::process(std::span<const std::byte> bytes)
{
    if (const auto hook = currentProcessHook()) {
        hook(m_sums.bytes);
    }
    m_sums.crc32 = crc32Update(m_sums.crc32, bytes);
    m_sha.update(bytes);
    m_sums.bytes += bytes.size();
}

void BackgroundChecksum::run()
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_hasWork.wait(lock, [this] { return m_abort || !m_queue.empty(); });
        if (m_abort) {
            return;
        }
        std::vector<std::byte> buffer = std::move(m_queue.front());
        m_queue.pop_front();
        m_hashing = true;
        lock.unlock();
        try {
            process(buffer);
        } catch (...) {
            lock.lock();
            // Keep the failure for the caller and stop: nothing after a
            // chunk that was not hashed can give a true sum. feed() and
            // finish() rethrow it.
            m_error = std::current_exception();
            m_queue.clear();
            m_queuedBytes = 0;
            m_hashing = false;
            m_hasRoom.notify_all();
            return;
        }
        lock.lock();
        m_hashing = false;
        m_queuedBytes -= buffer.size();
        buffer.clear();
        // A spare only saves the next feed() an allocation. If there is no
        // memory to keep it, it goes; an exception must not leave the
        // thread (that would end the process), and the thread now lives
        // from one entry to the next.
        try {
            m_spare.push_back(std::move(buffer));
        } catch (const std::bad_alloc &) {
        }
        m_hasRoom.notify_all();
    }
}

void BackgroundChecksum::feed(std::span<const std::byte> bytes)
{
    assert(!m_finished && "BackgroundChecksum::feed() after finish()");
    if (bytes.empty()) {
        return;
    }
    if (!m_thread.joinable()) {
        process(bytes);
        return;
    }
    std::unique_lock lock(m_mutex);
    // One buffer may always be queued, however large, so a chunk bigger than
    // the bound cannot wait forever on an empty queue.
    m_hasRoom.wait(lock, [this] { return m_error || m_queue.empty() || m_queuedBytes < m_maxQueuedBytes; });
    if (m_error) {
        std::rethrow_exception(m_error);
    }
    std::vector<std::byte> buffer;
    if (!m_spare.empty()) {
        buffer = std::move(m_spare.back());
        m_spare.pop_back();
    }
    lock.unlock();
    buffer.assign(bytes.begin(), bytes.end());
    noteBufferCapacity(buffer.capacity());
    lock.lock();
    const std::size_t size = buffer.size();
    m_queue.push_back(std::move(buffer));
    m_queuedBytes += size;
    lock.unlock();
    m_hasWork.notify_one();
}

Checksums BackgroundChecksum::finish()
{
    assert(!m_finished && "BackgroundChecksum::finish() called twice");
    m_finished = true;
    if (m_thread.joinable()) {
        std::unique_lock lock(m_mutex);
        // Idle, or stopped by a failure: either way the thread no longer
        // touches m_sums and m_sha until the next feed().
        m_hasRoom.wait(lock, [this] { return m_error || (m_queue.empty() && !m_hashing); });
        if (m_error) {
            std::rethrow_exception(m_error);
        }
    }
    m_sums.sha256 = m_sha.finish();
    return m_sums;
}

void BackgroundChecksum::restart(std::uint32_t crcSoFar, const Sha256 &shaSoFar, std::uint64_t bytesSoFar)
{
    assert(m_finished && !m_error && "BackgroundChecksum::restart() before finish(), or after a failure");
    m_sha = shaSoFar;
    m_sums = Checksums{};
    m_sums.crc32 = crcSoFar;
    m_sums.bytes = bytesSoFar;
    m_finished = false;
}

}  // namespace seabass::infrastructure::hashing
