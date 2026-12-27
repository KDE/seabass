// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/restore_aside_record.hpp"

#include <algorithm>
#include <functional>
#include <utility>
#include <fstream>
#include <optional>
#include <vector>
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

std::function<bool(const fs::path &)> &readFailsForTests()
{
    static std::function<bool(const fs::path &)> fails;
    return fails;
}

// A record as mainFileRecord() writes it, split into size and hash; empty
// when it is not one.
struct SizeAndHash
{
    std::string size;
    std::string mtime;  // Unix seconds
    std::string hash;
};

// `record` without AsideKeptInDoubtLine, and whether it had it.
std::string_view withoutKeptInDoubtLine(std::string_view record, bool *had = nullptr)
{
    const bool ends = record.ends_with(AsideKeptInDoubtLine);
    if (had != nullptr) {
        *had = ends;
    }
    return ends ? record.substr(0, record.size() - AsideKeptInDoubtLine.size()) : record;
}

std::optional<SizeAndHash> sizeAndHashOf(std::string_view record)
{
    record = withoutKeptInDoubtLine(record);
    constexpr std::string_view Header = "seabass-restore-aside-main\t2\n";
    if (!record.starts_with(Header)) {
        return std::nullopt;
    }
    record.remove_prefix(Header.size());
    std::vector<std::string_view> lines;
    while (!record.empty()) {
        const std::size_t end = record.find('\n');
        if (end == std::string_view::npos) {
            return std::nullopt;  // cut short
        }
        lines.push_back(record.substr(0, end));
        record.remove_prefix(end + 1);
    }
    const auto digits = [](std::string_view text, bool sign) {
        if (sign && text.starts_with('-')) {
            text.remove_prefix(1);
        }
        return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    const auto hex = [](std::string_view text) {
        return text.size() == 64
            && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    if (lines.size() != 3 || !digits(lines[0], false) || !digits(lines[1], true) || !hex(lines[2])) {
        return std::nullopt;
    }
    return SizeAndHash{std::string(lines[0]), std::string(lines[1]), std::string(lines[2])};
}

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
    if (readFailsForTests() && readFailsForTests()(main)) {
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
    return withoutKeptInDoubtLine(recorded) == now;
}

bool asideRecordNamesAnotherFile(const fs::path &main, const fs::path &aside)
{
    std::ifstream in(longPathSafe(asideRecordPath(aside)), std::ios::binary);
    if (!in) {
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return false;
    }
    bool inDoubt = false;
    withoutKeptInDoubtLine(text, &inDoubt);
    if (inDoubt) {
        return false;
    }
    const std::optional<SizeAndHash> recorded = sizeAndHashOf(text);
    if (!recorded) {
        return false;
    }
    const std::optional<SizeAndHash> now = sizeAndHashOf(mainFileRecord(main));
    if (!now) {
        return false;
    }
    return now->size != recorded->size || now->hash != recorded->hash;
}

bool asideKeptInDoubt(const fs::path &aside)
{
    std::ifstream in(longPathSafe(asideRecordPath(aside)), std::ios::binary);
    if (!in) {
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    bool had = false;
    withoutKeptInDoubtLine(text, &had);
    return had && !in.bad();
}

std::optional<hashing::Sha256Digest> contentHashOf(const fs::path &path, std::uintmax_t size)
{
    if (readFailsForTests() && readFailsForTests()(path)) {
        return std::nullopt;
    }
    std::ifstream in(longPathSafe(path), std::ios::binary);
    if (!in) {
        return std::nullopt;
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
        return std::nullopt;
    }
    return hasher.finish();
}

void setMainFileRecordReadFailsForTests(std::function<bool(const fs::path &)> fails)
{
    readFailsForTests() = std::move(fails);
}

std::string withKeptInDoubtLine(const std::string &record)
{
    bool had = false;
    withoutKeptInDoubtLine(record, &had);
    return had ? record : record + std::string(AsideKeptInDoubtLine);
}

AsideRecordAnswer compareWithAsideRecord(const fs::path &main, const fs::path &aside)
{
    std::ifstream in(longPathSafe(asideRecordPath(aside)), std::ios::binary);
    if (!in) {
        return AsideRecordAnswer::RecordUnreadable;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return AsideRecordAnswer::RecordUnreadable;
    }
    const std::string recorded(withoutKeptInDoubtLine(text));
    if (recorded.empty()) {
        return AsideRecordAnswer::RecordEmpty;
    }
    const std::optional<SizeAndHash> fields = sizeAndHashOf(recorded);
    if (!fields) {
        return AsideRecordAnswer::RecordUnreadable;
    }
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(main), ec);
    if (ec) {
        return AsideRecordAnswer::MainUnreadable;
    }
    const fs::file_time_type mtime = fs::last_write_time(longPathSafe(main), ec);
    if (ec) {
        return AsideRecordAnswer::MainUnreadable;
    }
    if (std::to_string(size) != fields->size || std::to_string(toUnixSeconds(mtime)) != fields->mtime) {
        return AsideRecordAnswer::Changed;
    }
    const std::string now = mainFileRecord(main);
    if (now.empty()) {
        return AsideRecordAnswer::MainUnreadable;
    }
    return now == recorded ? AsideRecordAnswer::Same : AsideRecordAnswer::Changed;
}

}  // namespace seabass::infrastructure::stick_backup
