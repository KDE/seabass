// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/system/available_memory.hpp"

#include <fstream>
#include <string>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure::system
{

#if defined(__linux__)
namespace
{

std::optional<std::uint64_t> meminfoBytes(const std::string &wanted)
{
    std::ifstream in("/proc/meminfo");
    std::string name;
    std::uint64_t kilobytes = 0;
    std::string unit;
    while (in >> name >> kilobytes) {
        if (name == wanted) {
            return kilobytes * 1024;
        }
        std::getline(in, unit);
    }
    return std::nullopt;
}

}  // namespace
#endif

std::uint64_t freeSwapBytes()
{
#if defined(__linux__)
    return meminfoBytes("SwapFree:").value_or(0);
#else
    return 0;
#endif
}

std::optional<std::uint64_t> availableMemoryBytes()
{
#if defined(__APPLE__)
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page = 0;
    // Asked a few times a second while a track waits: the port is given
    // back each time, or its references pile up.
    const mach_port_t host = mach_host_self();
    const bool read = host_page_size(host, &page) == KERN_SUCCESS
                      && host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count)
                             == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!read) {
        return std::nullopt;
    }
    return (static_cast<std::uint64_t>(stats.free_count) + stats.inactive_count + stats.purgeable_count)
           * static_cast<std::uint64_t>(page);
#elif defined(__linux__)
    return meminfoBytes("MemAvailable:");
#elif defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(status.ullAvailPhys);
#else
    return std::nullopt;
#endif
}

}  // namespace seabass::infrastructure::system
