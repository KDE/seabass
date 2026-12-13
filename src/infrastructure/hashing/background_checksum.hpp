// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"

namespace seabass::infrastructure::hashing
{

struct Checksums
{
    std::uint32_t crc32 = 0;
    Sha256Digest sha256{};
    std::uint64_t bytes = 0;
};

// CRC-32 and SHA-256 of a byte stream, computed on a second thread while the
// caller goes on reading and writing the same bytes (restore of a stick
// backup: the hash used to be the largest single cost, in series with the
// write). feed() copies the bytes into a bounded queue and returns; finish()
// waits until everything fed has been hashed and returns the sums. Nothing
// is decided here: the caller compares the sums exactly as it would have
// compared them computed inline, before it renames the file into place.
//
// If the caller leaves early (an exception from the read or the write), the
// destructor drops what is queued and joins the thread. If the thread cannot
// be started the sums are computed inline in feed(): slower, never wrong.
class BackgroundChecksum
{
public:
    // `maxQueuedBytes` bounds the memory held between the caller and the
    // hashing thread; feed() waits when the thread is that far behind. Peak
    // memory is about the bound plus two chunks: the one being hashed is
    // counted, and one more may be copied in after the last check. With
    // `useThread` false everything is hashed inline in feed() (small inputs,
    // where starting a thread costs more than it saves).
    explicit BackgroundChecksum(std::size_t maxQueuedBytes = 8u << 20,
                                Sha256::Implementation implementation = Sha256::Implementation::Automatic,
                                bool useThread = true);
    ~BackgroundChecksum();
    BackgroundChecksum(const BackgroundChecksum &) = delete;
    BackgroundChecksum &operator=(const BackgroundChecksum &) = delete;

    void feed(std::span<const std::byte> bytes);
    // May be called once; feed() after it is a logic error.
    Checksums finish();

private:
    void run();
    void process(std::span<const std::byte> bytes);
    void stopThread();

    const std::size_t m_maxQueuedBytes;
    Sha256 m_sha;
    Checksums m_sums;

    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_hasWork;   // for the thread
    std::condition_variable m_hasRoom;   // for feed(): room in the queue
    std::deque<std::vector<std::byte>> m_queue;
    std::vector<std::vector<std::byte>> m_spare;
    std::size_t m_queuedBytes = 0;
    bool m_closed = false;   // no more input
    bool m_abort = false;    // drop everything and stop
    bool m_finished = false;
};

}  // namespace seabass::infrastructure::hashing
