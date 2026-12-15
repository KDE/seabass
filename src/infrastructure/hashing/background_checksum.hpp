// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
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

// zlib's crc32 over any number of bytes. Its length argument is a 32-bit
// uInt, so a span of 4 GiB or more is fed in pieces of 1 GiB rather than
// cast down (which would quietly hash only the remainder).
std::uint32_t crc32Update(std::uint32_t crc, std::span<const std::byte> bytes);

// CRC-32 and SHA-256 of a byte stream, computed on a second thread while the
// caller goes on reading and writing the same bytes (restore of a stick
// backup: the hash used to be the largest single cost, in series with the
// write). feed() copies the bytes into a bounded queue and returns; finish()
// waits until everything fed has been hashed and returns the sums. The
// archive writer uses it the same way for the large entries of a backup. Nothing
// is decided here: the caller compares the sums exactly as it would have
// compared them computed inline, before it renames the file into place.
//
// If the caller leaves early (an exception from the read or the write), the
// destructor drops what is queued and joins the thread. If the thread cannot
// be started the sums are computed inline in feed(): slower, never wrong.
//
// An exception thrown while hashing on the thread is kept and rethrown to
// the caller from the next feed() or from finish(), so a failure there ends
// the caller's work the same way a failure inline would.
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
    // Continues sums already begun inline: `crcSoFar`, `shaSoFar` and
    // `bytesSoFar` describe the bytes before the first feed(). The archive
    // writer starts hashing inline and moves to the thread once an entry
    // turns out to be large.
    BackgroundChecksum(std::uint32_t crcSoFar, const Sha256 &shaSoFar, std::uint64_t bytesSoFar,
                       std::size_t maxQueuedBytes = 8u << 20);
    ~BackgroundChecksum();
    BackgroundChecksum(const BackgroundChecksum &) = delete;
    BackgroundChecksum &operator=(const BackgroundChecksum &) = delete;

    // Copies `bytes` into one queued buffer, so the caller hands in chunks
    // (the archive writer slices at 1 MiB), not whole files: the buffer's
    // capacity is kept as a spare for the rest of this object's life.
    void feed(std::span<const std::byte> bytes);
    // Waits until everything fed has been hashed and returns the sums. The
    // thread stays, idle, until restart() or the destructor. feed() or
    // finish() after it, without restart() in between, is a logic error.
    Checksums finish();
    // After finish() returned: begins the next stream, with the sums already
    // begun inline as in the constructor above, on the same thread and with
    // the same buffers. The archive writer hashes one large entry after the
    // other this way, without a thread start and fresh memory for each.
    void restart(std::uint32_t crcSoFar, const Sha256 &shaSoFar, std::uint64_t bytesSoFar);

    // Tests only: called before each chunk is hashed, on whichever thread
    // hashes it, with the byte count hashed so far. A hook that throws
    // stands in for a failure on the hashing thread. Read for every chunk,
    // so it applies to instances that already exist; pass {} to clear.
    static void setProcessHookForTesting(std::function<void(std::uint64_t)> hook);
    // Tests only: hashing threads of all instances that are started and
    // not yet joined. Counted the same on every platform, unlike /proc.
    static int liveThreadsForTesting();
    // Tests only: the largest capacity any queued or spare buffer of any
    // instance has reached since the last reset. feed() copies what it is
    // given into one buffer, so this is the largest single feed().
    static std::size_t largestBufferForTesting();
    static void resetLargestBufferForTesting();

private:
    void startThread();
    void run();
    void process(std::span<const std::byte> bytes);
    void stopThread();

    const std::size_t m_maxQueuedBytes;
    Sha256 m_sha;
    Checksums m_sums;
    std::exception_ptr m_error;  // thrown on the thread; guarded by m_mutex

    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_hasWork;   // for the thread
    std::condition_variable m_hasRoom;   // for feed(): room in the queue
    std::deque<std::vector<std::byte>> m_queue;
    std::vector<std::vector<std::byte>> m_spare;
    std::size_t m_queuedBytes = 0;
    bool m_hashing = false;  // the thread holds a chunk outside the queue
    bool m_abort = false;    // drop everything and stop
    bool m_finished = false;
};

}  // namespace seabass::infrastructure::hashing
