// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/stick_trouble_history.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *Header = "# Seabass: what went wrong with each stick: when (unix time), stick id, what";
constexpr int LockAttempts = 100;
constexpr auto LockRetry = std::chrono::milliseconds(20);

std::string field(std::string value)
{
    std::replace_if(
        value.begin(), value.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
    return value;
}

}  // namespace

fs::path StickTroubleHistory::defaultPath()
{
    return appDataDirectory() / "stick-trouble-history.tsv";
}

StickTroubleHistory::StickTroubleHistory(fs::path path) : m_path(std::move(path)) {}

std::vector<StickTroubleHistory::Line> StickTroubleHistory::readAll() const
{
    std::vector<Line> lines;
    std::error_code ec;
    if (!fs::exists(longPathSafe(m_path), ec) && !ec) {
        return lines;
    }
    std::string why;
    const auto bytes = readWholeFile(m_path, &why);
    if (!bytes) {
        // Not an empty history: written back, that would lose every note.
        throw std::runtime_error("could not read " + pathToUtf8(m_path) + ": " + why);
    }
    std::istringstream in(*bytes);
    std::string text;
    while (std::getline(in, text)) {
        if (!text.empty() && text.back() == '\r') {
            text.pop_back();
        }
        if (text.empty() || text[0] == '#') {
            continue;
        }
        Line line;
        line.text = text;
        const std::size_t first = text.find('\t');
        const std::size_t second = first == std::string::npos ? first : text.find('\t', first + 1);
        if (second != std::string::npos) {
            const char *const end = text.data() + first;
            // charconv-ok: atUnix is a std::int64_t (no_float_charconv_test cannot see a member's type)
            const auto number = std::from_chars(text.data(), end, line.note.atUnix);
            const auto event = domain::stickTroubleEventFrom(text.substr(second + 1));
            if (number.ec == std::errc() && number.ptr == end && event) {
                line.stickIdentifier = text.substr(first + 1, second - first - 1);
                line.note.event = *event;
                line.known = true;
            }
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

std::vector<domain::StickTroubleNote> StickTroubleHistory::forStick(const std::string &stickIdentifier) const
{
    std::vector<domain::StickTroubleNote> notes;
    const std::string stick = field(stickIdentifier);
    for (const Line &line : readAll()) {
        if (line.known && line.stickIdentifier == stick) {
            notes.push_back(line.note);
        }
    }
    return notes;
}

void StickTroubleHistory::append(const std::string &stickIdentifier, const domain::StickTroubleNote &note)
{
    const std::string stick = field(stickIdentifier);
    if (stick.empty()) {
        return;  // a stick that cannot be told from another gets no note
    }
    std::error_code ec;
    fs::create_directories(m_path.parent_path(), ec);
    fs::path lockPath = m_path;
    lockPath += ".lock";
    std::unique_ptr<backup::StickWriteLock> lock;
    for (int attempt = 0; !lock; ++attempt) {
        try {
            lock = std::make_unique<backup::StickWriteLock>(lockPath);
        } catch (const backup::StickBusyError &) {
            if (attempt >= LockAttempts) {
                throw std::runtime_error("another Seabass is writing " + pathToUtf8(m_path));
            }
            std::this_thread::sleep_for(LockRetry);
        }
    }
    std::vector<Line> lines = readAll();
    using Event = domain::StickTroubleNote::Event;
    // The note this one repeats: the last of its kind, as long as the other
    // of a write error and a clean save does not come after it.
    const domain::StickTroubleNote *last = nullptr;
    for (const Line &line : lines) {
        if (!line.known || line.stickIdentifier != stick) {
            continue;
        }
        if (line.note.event == note.event) {
            last = &line.note;
        } else if ((note.event == Event::WriteError && line.note.event == Event::CleanSave)
                   || (note.event == Event::CleanSave && line.note.event == Event::WriteError)) {
            last = nullptr;
        }
    }
    const std::int64_t again = note.event == Event::CleanSave ? domain::CleanSaveEverySeconds
        : note.event == Event::WriteError || note.event == Event::ReadError ? SameEventSeconds
                                                                            : 0;
    if (last && note.atUnix >= last->atUnix && note.atUnix - last->atUnix < again) {
        return;
    }
    lines.push_back({std::to_string(note.atUnix) + '\t' + stick + '\t' + domain::nameOf(note.event), stick, note, true});
    // Of the same kind, so that a run of read errors does not push out the
    // one repair that failed.
    const auto same = [&](const Line &line) {
        return line.known && line.stickIdentifier == stick && line.note.event == note.event;
    };
    auto tooMany = std::count_if(lines.begin(), lines.end(), same) - kKeep;
    std::erase_if(lines, [&](const Line &line) { return same(line) && tooMany-- > 0; });
    std::string out = std::string(Header) + '\n';
    for (const Line &line : lines) {
        out += line.text + '\n';
    }
    if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(m_path), out, infrastructure::WhenOpen::Fail)) {
        throw std::runtime_error("could not write " + pathToUtf8(m_path));
    }
}

}  // namespace seabass::infrastructure::local
