// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/own_checkpoint.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

namespace
{

// The log's layout: https://www.sqlite.org/fileformat2.html#walformat
constexpr std::uint64_t LogHeader = 32;
constexpr std::uint64_t FrameHeader = 24;

std::uint32_t bigEndian(const std::vector<char> &bytes, std::size_t at)
{
    std::uint32_t value = 0;
    for (std::size_t i = at; i < at + 4; ++i) {
        value = value << 8 | static_cast<unsigned char>(bytes[i]);
    }
    return value;
}

bool readAt(std::ifstream &in, std::uint64_t at, std::vector<char> &into)
{
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(into.data(), static_cast<std::streamsize>(into.size()));
    return in.good();
}

struct Log {
    std::uint32_t pageSize = 0;
    // Page number, from 1, to where in the file its committed frames hold it.
    std::map<std::uint32_t, std::vector<std::uint64_t>> pages;
};

std::optional<Log> readLog(std::ifstream &in, std::uint64_t size)
{
    std::vector<char> header(LogHeader);
    if (!readAt(in, 0, header) || (bigEndian(header, 0) & ~1U) != 0x377f0682U) {
        return std::nullopt;
    }
    Log log;
    log.pageSize = bigEndian(header, 8);
    // The checkpoint count: above 0 the log was started over, over frames
    // that may be in the database.
    if (log.pageSize < 512 || log.pageSize > 65536 || (log.pageSize & (log.pageSize - 1)) != 0 || bigEndian(header, 12) != 0) {
        return std::nullopt;
    }
    std::vector<std::pair<std::uint32_t, std::uint64_t>> uncommitted;
    std::vector<char> frame(FrameHeader);
    for (std::uint64_t at = LogHeader; at + FrameHeader + log.pageSize <= size; at += FrameHeader + log.pageSize) {
        if (!readAt(in, at, frame)) {
            return std::nullopt;
        }
        // Another salt: left from an earlier round of the log.
        if (!std::equal(frame.begin() + 8, frame.begin() + 16, header.begin() + 16)) {
            break;
        }
        uncommitted.emplace_back(bigEndian(frame, 0), at + FrameHeader);
        if (bigEndian(frame, 4) != 0) {
            for (const auto &[page, where] : uncommitted) {
                log.pages[page].push_back(where);
            }
            uncommitted.clear();
        }
    }
    return log;
}

}  // namespace

PagesFrom whereChangedPagesAreFrom(const fs::path &database, const fs::path &copy)
{
    const auto beside = [&database](const char *suffix) { return longPathSafe(pathFromUtf8(pathToUtf8(database) + suffix)); };
    std::error_code ec;
    const std::uint64_t size = fs::file_size(longPathSafe(database), ec);
    const std::uint64_t was = ec ? 0 : fs::file_size(longPathSafe(copy), ec);
    const std::uint64_t logSize = ec ? 0 : fs::file_size(beside("-wal"), ec);
    if (ec) {
        return PagesFrom::BothOrUnsure;
    }
    const std::uint64_t journal = fs::file_size(beside("-journal"), ec);
    if ((!ec && journal > 0) || (ec && ec != std::errc::no_such_file_or_directory)) {
        return PagesFrom::BothOrUnsure;
    }
    std::ifstream now(longPathSafe(database), std::ios::binary);
    std::ifstream before(longPathSafe(copy), std::ios::binary);
    std::ifstream frames(beside("-wal"), std::ios::binary);
    const std::optional<Log> log = readLog(frames, logSize);
    if (!log || size < was || size % log->pageSize != 0 || was % log->pageSize != 0) {
        return PagesFrom::BothOrUnsure;
    }
    bool ours = false;
    bool others = false;
    std::vector<char> page(log->pageSize);
    std::vector<char> old(log->pageSize);
    for (std::uint64_t at = 0; at < size && !(ours && others); at += log->pageSize) {
        if (!readAt(now, at, page) || (at < was && !readAt(before, at, old))) {
            return PagesFrom::BothOrUnsure;
        }
        if (at < was && page == old) {
            continue;
        }
        bool inLog = false;
        if (const auto held = log->pages.find(static_cast<std::uint32_t>(at / log->pageSize + 1)); held != log->pages.end()) {
            for (const std::uint64_t where : held->second) {
                if (!readAt(frames, where, old)) {
                    return PagesFrom::BothOrUnsure;
                }
                inLog = inLog || page == old;
            }
        }
        (inLog ? ours : others) = true;
    }
    return ours && others ? PagesFrom::BothOrUnsure : others ? PagesFrom::Elsewhere : PagesFrom::OurLog;
}

}  // namespace seabass::infrastructure
