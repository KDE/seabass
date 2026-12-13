// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/hashing/background_checksum.hpp"

#include <zlib.h>

#include <algorithm>
#include <cassert>
#include <cstring>
#include <system_error>

namespace seabass::infrastructure::hashing
{

BackgroundChecksum::BackgroundChecksum(std::size_t maxQueuedBytes, Sha256::Implementation implementation, bool useThread)
    : m_maxQueuedBytes(std::max<std::size_t>(maxQueuedBytes, 1)), m_sha(implementation)
{
    if (!useThread) {
        return;
    }
    try {
        m_thread = std::thread([this] { run(); });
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
}

void BackgroundChecksum::process(std::span<const std::byte> bytes)
{
    m_sums.crc32 = static_cast<std::uint32_t>(
        ::crc32(m_sums.crc32, reinterpret_cast<const Bytef *>(bytes.data()), static_cast<uInt>(bytes.size())));
    m_sha.update(bytes);
    m_sums.bytes += bytes.size();
}

void BackgroundChecksum::run()
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_hasWork.wait(lock, [this] { return m_abort || !m_queue.empty() || m_closed; });
        if (m_abort) {
            return;
        }
        if (m_queue.empty()) {
            return;  // closed and drained
        }
        std::vector<std::byte> buffer = std::move(m_queue.front());
        m_queue.pop_front();
        lock.unlock();
        process(buffer);
        lock.lock();
        m_queuedBytes -= buffer.size();
        buffer.clear();
        m_spare.push_back(std::move(buffer));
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
    m_hasRoom.wait(lock, [this] { return m_queue.empty() || m_queuedBytes < m_maxQueuedBytes; });
    std::vector<std::byte> buffer;
    if (!m_spare.empty()) {
        buffer = std::move(m_spare.back());
        m_spare.pop_back();
    }
    lock.unlock();
    buffer.assign(bytes.begin(), bytes.end());
    lock.lock();
    m_queuedBytes += buffer.size();
    m_queue.push_back(std::move(buffer));
    lock.unlock();
    m_hasWork.notify_one();
}

Checksums BackgroundChecksum::finish()
{
    assert(!m_finished && "BackgroundChecksum::finish() called twice");
    m_finished = true;
    if (m_thread.joinable()) {
        {
            std::lock_guard lock(m_mutex);
            m_closed = true;
        }
        m_hasWork.notify_all();
        m_thread.join();
    }
    m_sums.sha256 = m_sha.finish();
    return m_sums;
}

}  // namespace seabass::infrastructure::hashing
