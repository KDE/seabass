// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <zlib.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/hashing/background_checksum.hpp"

using namespace seabass::infrastructure::hashing;

namespace
{

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

std::vector<std::byte> pattern(std::size_t size)
{
    std::vector<std::byte> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::byte>((i * 131 + i / 97) & 0xff);
    }
    return bytes;
}

}  // namespace

int main()
{
    const std::vector<std::byte> data = pattern(9'000'017);
    const Sha256Digest wantSha = Sha256::of(std::span<const std::byte>(data));
    const std::uint32_t wantCrc = static_cast<std::uint32_t>(
        ::crc32(0, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())));

    // Same sums as computing inline, whatever the chunking or the queue bound
    // (a bound of 1 byte makes every feed() wait for the thread).
    for (const std::size_t queueBound : {std::size_t(1), std::size_t(64 * 1024), std::size_t(8u << 20)}) {
        for (const std::size_t chunk : {std::size_t(1000), std::size_t(65536), std::size_t(1u << 20), std::size_t(333333)}) {
            for (const Sha256::Implementation implementation : {Sha256::Implementation::Automatic, Sha256::Implementation::Scalar}) {
                BackgroundChecksum sums(queueBound, implementation);
                for (std::size_t at = 0; at < data.size(); at += chunk) {
                    sums.feed(std::span<const std::byte>(data).subspan(at, std::min(chunk, data.size() - at)));
                }
                const Checksums result = sums.finish();
                check(result.sha256 == wantSha, "sha256 matches (bound " + std::to_string(queueBound) + ", chunk " + std::to_string(chunk) + ")");
                check(result.crc32 == wantCrc, "crc32 matches");
                check(result.bytes == data.size(), "byte count matches");
            }
        }
    }
    std::cout << "case 1 (sums equal the inline sums for every chunking and queue bound) OK\n";

    {
        BackgroundChecksum empty;
        const Checksums result = empty.finish();
        check(result.bytes == 0 && result.crc32 == 0, "empty stream: no bytes, crc 0");
        check(toHex(result.sha256) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "empty stream: SHA-256 of nothing");
    }
    // Inline mode (no thread) gives the same sums.
    {
        BackgroundChecksum inlineSums(1u << 20, Sha256::Implementation::Automatic, false);
        for (std::size_t at = 0; at < data.size(); at += 70001) {
            inlineSums.feed(std::span<const std::byte>(data).subspan(at, std::min<std::size_t>(70001, data.size() - at)));
        }
        const Checksums result = inlineSums.finish();
        check(result.sha256 == wantSha && result.crc32 == wantCrc && result.bytes == data.size(), "inline mode matches");
    }
    std::cout << "case 2 (empty stream, inline mode) OK\n";

    // One flipped byte changes both sums: the caller's comparison sees it.
    {
        std::vector<std::byte> damaged = data;
        damaged[4'000'000] ^= std::byte{0x01};
        BackgroundChecksum sums;
        sums.feed(damaged);
        const Checksums result = sums.finish();
        check(result.sha256 != wantSha, "a flipped byte changes the SHA-256");
        check(result.crc32 != wantCrc, "a flipped byte changes the CRC");
    }
    std::cout << "case 3 (damage shows in both sums) OK\n";

    // A caller that leaves early (the read or write threw) must not hang or
    // leak the thread, with the queue empty, partly full or full.
    for (const std::size_t queueBound : {std::size_t(1), std::size_t(8u << 20)}) {
        const auto start = std::chrono::steady_clock::now();
        try {
            BackgroundChecksum sums(queueBound);
            for (int i = 0; i < 40; ++i) {
                sums.feed(std::span<const std::byte>(data).subspan(0, 1u << 20));
                if (i == 20) {
                    throw std::runtime_error("cancelled mid-file");
                }
            }
            check(false, "the exception must propagate");
        } catch (const std::runtime_error &) {
        }
        const auto took = std::chrono::steady_clock::now() - start;
        check(took < std::chrono::seconds(10), "abandoning mid-stream returns promptly");
    }
    {
        BackgroundChecksum unused;  // never fed, never finished
    }
    std::cout << "case 4 (abandoned mid-stream: joins, no hang) OK\n";

    std::cout << "all cases passed\n";
    return 0;
}
