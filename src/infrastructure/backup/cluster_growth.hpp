// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace seabass::infrastructure::backup
{

// The room files take for good when they are replaced by larger ones, one
// at a time (a temporary file, then a rename): whole clusters, and only those
// a file did not have yet. One that grows inside its last cluster takes none.
//
// The stick's cluster is not asked for: FAT and exFAT have 512 bytes to
// 128 KB (exFAT over 32 GB, as Windows formats it), so all files are added up
// for each size and the largest sum counts. A flat 64 KB for each file asked
// 940 MB for 15000 files; most of them grow by nothing.
class ClusterGrowth
{
public:
    static constexpr std::uint64_t LargestCluster = 128 * 1024;

    // A file of `now` bytes, 0 for one that is not there, that will have
    // `then`.
    void add(std::uint64_t now, std::uint64_t then)
    {
        std::uint64_t cluster = LargestCluster;
        for (std::uint64_t &sum : m_bytes) {
            const std::uint64_t before = clusters(now, cluster);
            const std::uint64_t after = clusters(then, cluster);
            sum += after > before ? (after - before) * cluster : 0;
            cluster /= 2;
        }
    }
    // Folders that are not there, each a cluster.
    void addFolders(std::uint64_t folders)
    {
        std::uint64_t cluster = LargestCluster;
        for (std::uint64_t &sum : m_bytes) {
            sum += folders * cluster;
            cluster /= 2;
        }
    }
    std::uint64_t bytes() const { return *std::max_element(m_bytes.begin(), m_bytes.end()); }

private:
    static std::uint64_t clusters(std::uint64_t bytes, std::uint64_t cluster)
    {
        return bytes / cluster + (bytes % cluster != 0 ? 1 : 0);
    }
    std::array<std::uint64_t, 9> m_bytes{};  // 128 KB down to 512 bytes
};

}  // namespace seabass::infrastructure::backup
