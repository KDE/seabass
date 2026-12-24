// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace seabass::testing
{

// export.pdb with no page left to add to its track table: a comment has
// only the room where its row is, as on a stick filled up since.
inline void leaveNoRoomForANewTrackPage(const std::filesystem::path &pdb)
{
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const auto u32 = [&bytes](std::size_t at) {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes.at(at + i))) << (8 * i);
        }
        return value;
    };
    // A table's entry: its type (0: tracks), then its empty candidate page,
    // which the last page no longer leads to.
    for (std::uint32_t table = 0; table < u32(8); ++table) {
        const std::size_t entry = 28 + 16 * static_cast<std::size_t>(table);
        if (u32(entry) == 0) {
            const std::uint32_t moved = u32(entry + 4) + 7;
            for (std::size_t i = 0; i < 4; ++i) {
                bytes.at(entry + 4 + i) = static_cast<char>((moved >> (8 * i)) & 0xFF);
            }
        }
    }
    std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
}

}  // namespace seabass::testing
