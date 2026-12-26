// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/restore_aside_record.hpp"

#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace fs = std::filesystem;

namespace
{

constexpr std::string_view SidecarAsideSuffix = RestoreAsideSuffix;
constexpr std::string_view AsideMainSuffix = RestoreAsideMainSuffix;

}  // namespace

// The record kept beside a -wal or -journal moved aside (`aside`).
fs::path asideRecordPath(const fs::path &aside)
{
    fs::path record = aside;
    record += std::string(AsideMainSuffix.substr(SidecarAsideSuffix.size()));
    return record;
}

// What a main file is, as far as its log is concerned: size, mtime and
// the SHA-256 of the whole file. Not only the header: in WAL mode page 1
// does not change on a commit, and FAT keeps mtimes to 2 seconds, so a
// header and a time can match a different main file. Read once, and only
// when a log is there. Empty when it cannot be read. A log is put back only
// beside a main file that still answers the same: put back beside any
// other, SQLite would replay its frames, or roll its pages back, over a
// different database.
std::string mainFileRecord(const fs::path &main)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    const fs::file_time_type mtime = fs::last_write_time(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    std::ifstream in(longPathSafe(main), std::ios::binary);
    if (!in) {
        return {};
    }
    hashing::Sha256 hasher;
    std::string chunk(1u << 20, '\0');
    std::uintmax_t read = 0;
    while (in) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        hasher.update(std::string_view(chunk.data(), got));
        read += got;
    }
    if (in.bad() || read != size) {
        return {};
    }
    // The mtime as Unix seconds, not the file clock's raw count: the
    // record is a file on the stick, and each standard library counts
    // file times from an epoch of its own (2174 with libstdc++, on Linux
    // as well as MinGW, 1601 with MSVC, 1970 only with libc++ on macOS),
    // so the raw count never matches across systems.
    return "seabass-restore-aside-main\t2\n" + std::to_string(size) + "\n"
           + std::to_string(toUnixSeconds(mtime)) + "\n"
           + hashing::toHex(hasher.finish()) + "\n";
}

// Whether `aside` has its record and `main` is still the file it names.
bool mainMatchesAsideRecord(const fs::path &main, const fs::path &aside)
{
    const std::string now = mainFileRecord(main);
    if (now.empty()) {
        return false;
    }
    std::ifstream in(longPathSafe(asideRecordPath(aside)), std::ios::binary);
    if (!in) {
        return false;
    }
    const std::string recorded((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return recorded == now;
}

}  // namespace seabass::infrastructure::stick_backup
