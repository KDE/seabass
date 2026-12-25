// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <system_error>

#ifdef __APPLE__
#include <cerrno>
#include <sys/statvfs.h>
#endif

namespace storageprobe
{

struct CountedBytes
{
    std::uintmax_t free = 0;
    std::uintmax_t available = 0;
};

// Apple's std::filesystem::space answers "all ones" for a count of zero, so a
// completely full disk reads as one with no end. Where the capacity is known,
// such a figure is taken from what statvfs counted instead (#470).
inline std::filesystem::space_info withCounted(std::filesystem::space_info info, const CountedBytes &counted)
{
    constexpr auto AllOnes = static_cast<std::uintmax_t>(-1);
    if (info.capacity == 0 || info.capacity == AllOnes) {
        return info;
    }
    if (info.free == AllOnes) {
        info.free = counted.free;
    }
    if (info.available == AllOnes) {
        info.available = counted.available;
    }
    return info;
}

// std::filesystem::space with that answer put right. Ask here, never there.
inline std::filesystem::space_info diskSpace(const std::filesystem::path &path, std::error_code &ec)
{
    std::filesystem::space_info info = std::filesystem::space(path, ec);
#ifdef __APPLE__
    constexpr auto AllOnes = static_cast<std::uintmax_t>(-1);
    if (!ec && (info.free == AllOnes || info.available == AllOnes)) {
        struct statvfs now {};
        if (::statvfs(path.c_str(), &now) != 0) {
            ec = std::error_code(errno, std::generic_category());
            return info;
        }
        info = withCounted(info, {std::uintmax_t{now.f_bfree} * now.f_frsize, std::uintmax_t{now.f_bavail} * now.f_frsize});
    }
#endif
    return info;
}

inline std::filesystem::space_info diskSpace(const std::filesystem::path &path)
{
    std::error_code ec;
    const std::filesystem::space_info info = diskSpace(path, ec);
    if (ec) {
        throw std::filesystem::filesystem_error("cannot read free space", path, ec);
    }
    return info;
}

}  // namespace storageprobe
