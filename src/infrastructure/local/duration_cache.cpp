// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/duration_cache.hpp"

#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/file_times.hpp"

#include <charconv>
#include <exception>
#include <locale>
#include <filesystem>
#include <system_error>
#include <fstream>
#include <sstream>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/flat_json.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace
{


std::string normalizeSeparators(std::string path)
{
    for (auto &c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
    return path;
}

// std::to_string would give a locale-independent but fixed 6-decimal
// form; ostringstream with enough precision round-trips the double
// without dragging in <format> for one call.
std::string toText(double value)
{
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.precision(6);
    oss << std::fixed << value;
    return oss.str();
}

std::string toText(long long value)
{
    return std::to_string(value);
}

// Deliberately NOT std::stod: that honours the global C locale, and
// QCoreApplication sets it from the environment on startup. On a machine
// whose locale uses a comma decimal separator, std::stod("377.207000")
// stops at the '.' and returns 377 -- so every cached entry silently
// failed to parse in the Qt-linked CLI while parsing fine in a non-Qt
// test binary. Mirrors toText()'s own imbue(classic()) on the way out.
std::optional<double> parseDouble(const std::string &text)
{
    std::istringstream iss(text);
    iss.imbue(std::locale::classic());
    double value = 0.0;
    iss >> value;
    if (iss.fail() || !iss.eof()) {
        return std::nullopt;
    }
    return value;
}

std::optional<long long> parseLongLong(const std::string &text)
{
    long long value = 0;
    auto *begin = text.data();
    auto *end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

struct FileStat
{
    long long sizeBytes = 0;
    long long mtimeSeconds = 0;
    bool ok = false;
};

FileStat statFile(const std::string &utf8Path)
{
    FileStat out;
    // Through pathFromUtf8, not the string itself: on Windows a
    // std::string path is read in the ANSI code page, and a non-ASCII
    // file name was a miss every time. It throws there for bytes that
    // are not UTF-8, which reads as "no such file".
    std::filesystem::path path;
    try {
        path = pathFromUtf8(utf8Path);
    } catch (const std::exception &) {
        return out;
    }
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return out;
    }
    auto mtime = seabass::infrastructure::lastWriteTime(path, ec);
    if (ec) {
        return out;
    }
    out.sizeBytes = static_cast<long long>(size);
    // As Unix time, floored: each standard library counts file times from
    // an epoch of its own (2174 with libstdc++, on Linux as well as MinGW,
    // 1601 with MSVC, 1970 only with libc++ on macOS) and a stick goes
    // between machines, so the raw count is not portable. floor rather
    // than duration_cast, so a time before 1970 rounds down to its own
    // second on every platform too.
    out.mtimeSeconds = static_cast<long long>(
        std::chrono::floor<std::chrono::seconds>(toSystemClock(mtime)).time_since_epoch().count());
    out.ok = true;
    return out;
}

}  // namespace

// The root in normalStickRoot()'s spelling first: relativeKey() compares
// it by prefix with the readers' normalized track paths, and a root such
// as "/media//x/STICK" or "STICK/." missed every one of them (#90).
DurationCache::DurationCache(std::string stickRoot)
    : m_stickRoot(normalizeSeparators(paths::normalStickRoot(stickRoot)))
{
    // The cache path from the root as normalStickRoot() gives it, BEFORE
    // the separator is stripped, as CachedAudioContentProbe does: a stick
    // at a drive root is "D:/" there, and stripped it is "D:", which joins
    // to the drive-relative "D:Seabass/..." on Windows; "/" would become
    // "" and put the cache in the working directory.
    m_cachePath = paths::stickDurationCache(pathFromUtf8(m_stickRoot));
    // Stripped only for relativeKey()'s prefix arithmetic.
    while (!m_stickRoot.empty() && m_stickRoot.back() == '/') {
        m_stickRoot.pop_back();
    }

    std::ifstream in(m_cachePath, std::ios::binary);
    if (!in) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        auto fields = parseFlatObject(line);
        if (!fields) {
            continue;  // a torn or hand-edited line costs one entry, not the cache
        }
        auto path = fields->find("path");
        auto duration = fields->find("duration");
        auto size = fields->find("size");
        auto mtime = fields->find("mtime");
        if (path == fields->end() || duration == fields->end() || size == fields->end() ||
            mtime == fields->end()) {
            continue;
        }
        auto parsedDuration = parseDouble(duration->second);
        auto parsedSize = parseLongLong(size->second);
        auto parsedMtime = parseLongLong(mtime->second);
        if (!parsedDuration || !parsedSize || !parsedMtime || *parsedDuration <= 0.0) {
            continue;
        }
        m_entries[normalizeSeparators(path->second)] =
            Entry{*parsedDuration, *parsedSize, *parsedMtime};
    }
}

std::string DurationCache::relativeKey(const std::string &absoluteFilePath) const
{
    std::string path = normalizeSeparators(absoluteFilePath);
    if (m_stickRoot.empty() || path.size() <= m_stickRoot.size() + 1) {
        return {};
    }
    if (path.compare(0, m_stickRoot.size(), m_stickRoot) != 0 || path[m_stickRoot.size()] != '/') {
        return {};
    }
    return path.substr(m_stickRoot.size() + 1);
}

std::optional<double> DurationCache::lookup(const std::string &absoluteFilePath) const
{
    const std::string key = relativeKey(absoluteFilePath);
    if (key.empty()) {
        return std::nullopt;
    }
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        return std::nullopt;
    }
    const FileStat current = statFile(absoluteFilePath);
    if (!current.ok || current.sizeBytes != it->second.sizeBytes ||
        current.mtimeSeconds != it->second.mtimeSeconds) {
        return std::nullopt;  // changed (or gone) since it was probed
    }
    return it->second.durationSeconds;
}

std::optional<double> DurationCache::lookupUnverified(const std::string &absoluteFilePath) const
{
    const std::string key = relativeKey(absoluteFilePath);
    if (key.empty()) {
        return std::nullopt;
    }
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        return std::nullopt;
    }
    return it->second.durationSeconds;
}

void DurationCache::store(const std::string &absoluteFilePath, double durationSeconds)
{
    if (durationSeconds <= 0.0) {
        return;
    }
    const std::string key = relativeKey(absoluteFilePath);
    if (key.empty()) {
        return;
    }
    const FileStat current = statFile(absoluteFilePath);
    if (!current.ok) {
        return;
    }
    m_entries[key] = Entry{durationSeconds, current.sizeBytes, current.mtimeSeconds};
    m_dirty = true;
}

void DurationCache::forget(const std::string &absoluteFilePath)
{
    const std::string key = relativeKey(absoluteFilePath);
    if (!key.empty() && m_entries.erase(key) > 0) {
        m_dirty = true;
    }
}

bool DurationCache::save()
{
    if (!m_dirty) {
        return true;
    }
    // Not while a backup or a restore has the stick (#402): the cache is
    // part of what it copies. Skipped and kept dirty: a save of this object
    // after the job writes it, and what an object gone by then measured is
    // measured again by the next pass. Nothing relies on it being kept.
    if (StickJobGate::instance().holds(m_cachePath)) {
        return true;
    }
    std::string out;
    for (const auto &[key, entry] : m_entries) {
        out += writeFlatObject({{"path", key},
                                {"duration", toText(entry.durationSeconds)},
                                {"size", toText(entry.sizeBytes)},
                                {"mtime", toText(entry.mtimeSeconds)}});
        out += "\n";
    }
    // The cache lives in <stick>/Seabass/caches now, which may not exist
    // yet: writeFileDurablyAtomic() writes to the path it is given and
    // does not create parents, so without this every save fails silently
    // on a stick Seabass has not written to before.
    std::error_code dirEc;
    std::filesystem::create_directories(m_cachePath.parent_path(), dirEc);
    if (!writeFileDurablyAtomic(pathToUtf8(m_cachePath), out, WhenOpen::Fail)) {
        return false;
    }
    m_dirty = false;
    return true;
}

}  // namespace seabass::infrastructure::local
