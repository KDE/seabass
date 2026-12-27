// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/file_times.hpp"

#include <chrono>

#if defined(_WIN32) && defined(__GLIBCXX__)
#include <cstdint>
#include <limits>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "infrastructure/long_paths.hpp"
#endif

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

FileTimeHooks &fileTimeHooksForTesting()
{
    static FileTimeHooks hooks;
    return hooks;
}

namespace
{

fs::file_time_type clockNow()
{
    const auto &clock = fileTimeHooksForTesting().clock;
    return clock ? clock() : fs::file_time_type::clock::now();
}

// One step, and another for a clock and a stick that do not agree.
constexpr std::chrono::seconds TwoSteps{4};

}  // namespace

bool timeIsWellAhead(fs::file_time_type modified)
{
    return modified - clockNow() > TwoSteps;
}

bool timeMayHideAWrite(fs::file_time_type modified)
{
    using namespace std::chrono;
    const fs::file_time_type now = clockNow();
    if (modified > now) {
        return true;
    }
    // Every file clock's epoch is a whole second of the Unix one.
    const bool wholeSecond = modified.time_since_epoch() % seconds(1) == fs::file_time_type::duration::zero();
    return wholeSecond && now - modified < TwoSteps;
}

namespace
{

fs::file_time_type asATestSaysIt(const fs::path &file, fs::file_time_type real)
{
    const auto &time = fileTimeHooksForTesting().time;
    return time ? time(file, real) : real;
}

}  // namespace

#if defined(_WIN32) && defined(__GLIBCXX__)

namespace
{

// FILETIME counts 100 ns since 1601-01-01, 11644473600 s before 1970.
constexpr std::int64_t TicksTo1970 = 116'444'736'000'000'000;

fs::path asked(const fs::path &file)
{
    return file.is_absolute() ? longPathSafe(file) : file;
}

// The file clock's count at 1970-01-01 (libstdc++'s file clock starts in
// 2174, so this is negative).
__int128 fileNanosecondsAt1970()
{
    using namespace std::chrono;
    const auto at1970 = file_clock::from_sys(sys_time<nanoseconds>{});  // file-clock-ok: MinGW's libstdc++ only
    return duration_cast<nanoseconds>(at1970.time_since_epoch()).count();
}

// A FILETIME as a file_time_type. One the file clock cannot hold
// (FILETIME 0, 1601, comes up; libstdc++'s clock spans about 1882 to
// 2466) is value_too_large with file_time_type::min(), as libstdc++'s
// own conversion answers it.
fs::file_time_type fromFileTime(const FILETIME &time, std::error_code &ec)
{
    const std::uint64_t ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    const __int128 fileNs = (static_cast<__int128>(ticks) - TicksTo1970) * 100 + fileNanosecondsAt1970();
    if (fileNs < std::numeric_limits<std::int64_t>::min() || fileNs > std::numeric_limits<std::int64_t>::max()) {
        ec = std::make_error_code(std::errc::value_too_large);
        return fs::file_time_type::min();
    }
    ec.clear();
    return fs::file_time_type(std::chrono::duration_cast<fs::file_time_type::duration>(
        std::chrono::nanoseconds(static_cast<std::int64_t>(fileNs))));
}

bool toFileTime(fs::file_time_type time, FILETIME &out)
{
    const __int128 fileNs = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
    __int128 sysNs = fileNs - fileNanosecondsAt1970();
    // Whole 100 ns ticks, rounded down for times before 1970 too.
    __int128 ticks = sysNs / 100;
    if (sysNs % 100 < 0) {
        --ticks;
    }
    ticks += TicksTo1970;
    if (ticks < 0 || ticks > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }
    const auto value = static_cast<std::uint64_t>(ticks);
    out.dwLowDateTime = static_cast<DWORD>(value & 0xFFFFFFFFULL);
    out.dwHighDateTime = static_cast<DWORD>(value >> 32);
    return true;
}

}  // namespace

namespace
{

fs::file_time_type readLastWriteTime(const fs::path &file, std::error_code &ec)
{
    const fs::path path = asked(file);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        // As last_write_time() would have answered: its error, its mapping.
        return fs::last_write_time(file, ec);
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return fromFileTime(data.ftLastWriteTime, ec);
    }
    // A link (a junction, a symbolic link): GetFileAttributesExW gave the
    // link's own times, and last_write_time() goes through it to what it
    // names. Opened without FILE_FLAG_OPEN_REPARSE_POINT, so does this; a
    // link to nothing fails to open and answers as last_write_time() does.
    const HANDLE handle =
        ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return fs::last_write_time(file, ec);
    }
    FILETIME written{};
    const BOOL got = ::GetFileTime(handle, nullptr, nullptr, &written);
    ::CloseHandle(handle);
    if (!got) {
        return fs::last_write_time(file, ec);
    }
    return fromFileTime(written, ec);
}

}  // namespace

fs::file_time_type lastWriteTime(const fs::path &file, std::error_code &ec)
{
    const fs::file_time_type time = readLastWriteTime(file, ec);
    return ec ? time : asATestSaysIt(file, time);
}

fs::file_time_type lastWriteTime(const fs::path &file)
{
    std::error_code ec;
    const fs::file_time_type time = lastWriteTime(file, ec);
    if (ec) {
        throw fs::filesystem_error("cannot get file time", file, ec);
    }
    return time;
}

void setLastWriteTime(const fs::path &file, fs::file_time_type time, std::error_code &ec)
{
    FILETIME when{};
    if (!toFileTime(time, when)) {
        ec = std::make_error_code(std::errc::value_too_large);
        return;
    }
    // FILE_FLAG_BACKUP_SEMANTICS: a folder opens too, which is what
    // libstdc++'s own setter lacks.
    const HANDLE handle = ::CreateFileW(asked(file).c_str(), FILE_WRITE_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
        return;
    }
    const BOOL set = ::SetFileTime(handle, nullptr, nullptr, &when);
    const DWORD error = set ? 0 : ::GetLastError();
    ::CloseHandle(handle);
    if (!set) {
        ec = std::error_code(static_cast<int>(error), std::system_category());
        return;
    }
    ec.clear();
}

void setLastWriteTime(const fs::path &file, fs::file_time_type time)
{
    std::error_code ec;
    setLastWriteTime(file, time, ec);
    if (ec) {
        throw fs::filesystem_error("cannot set file time", file, ec);
    }
}

#else

fs::file_time_type lastWriteTime(const fs::path &file, std::error_code &ec)
{
    const fs::file_time_type time = fs::last_write_time(file, ec);
    return ec ? time : asATestSaysIt(file, time);
}

fs::file_time_type lastWriteTime(const fs::path &file)
{
    return asATestSaysIt(file, fs::last_write_time(file));
}

void setLastWriteTime(const fs::path &file, fs::file_time_type time, std::error_code &ec)
{
    fs::last_write_time(file, time, ec);
}

void setLastWriteTime(const fs::path &file, fs::file_time_type time)
{
    fs::last_write_time(file, time);
}

#endif

}  // namespace seabass::infrastructure
