// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::backup
{

// A save names its backup records here, in the stick's backups folder,
// before it writes a single catalog file, and the note is removed once the
// save has finished. A note still there when a session opens means the last
// save never finished -- the stick was pulled, or Seabass stopped -- and
// those records are what Undo Last Save puts back.
//
// Undo used to know only the backups of a save made by the same session,
// in memory. Found in the macOS round 8 manual check P3 (issue #48): after
// a pull mid-sync, Discard and a fresh look at the page, the stick was
// half-written, its backup was complete on the stick, and Undo was not
// offered anywhere.
inline std::filesystem::path interruptedSaveNote(const std::string &backupDir)
{
    return pathFromUtf8(backupDir) / ".save-in-progress";
}

// One record id per line. Rewritten whole, durably, each time the save
// makes another record, so the note never names fewer records than exist.
inline bool noteSaveInProgress(const std::string &backupDir, const std::vector<std::string> &recordIds)
{
    std::string text;
    for (const std::string &id : recordIds) {
        text += id;
        text += '\n';
    }
    return writeFileDurablyAtomic(pathToUtf8(interruptedSaveNote(backupDir)), text);
}

inline std::vector<std::string> interruptedSaveRecords(const std::string &backupDir)
{
    std::vector<std::string> ids;
    std::ifstream in(interruptedSaveNote(backupDir));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            ids.push_back(line);
        }
    }
    return ids;
}

// The note as it is on the stick. `unreadable`: it is there and does not
// read as one that was written whole, so it may name any backup.
struct InterruptedSaveNote
{
    bool unreadable = false;
    // Then also: an I/O error, rather than something else in its place.
    bool readFailed = false;
    std::vector<std::string> ids;
};

inline InterruptedSaveNote readInterruptedSaveNote(const std::string &backupDir)
{
    const std::filesystem::path path = interruptedSaveNote(backupDir);
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(path, ec).type();
    if (type == std::filesystem::file_type::not_found) {
        return {};
    }
    const InterruptedSaveNote unreadable{true, false, {}};
    const InterruptedSaveNote readFailed{true, true, {}};
    if (type != std::filesystem::file_type::regular) {
        return type == std::filesystem::file_type::none ? readFailed : unreadable;
    }
    const auto size = std::filesystem::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (ec || !in) {
        return readFailed;
    }
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    // libc++ ends a failed read like the end of the file: the size tells.
    if (text.size() != size || text.empty() || text.back() != '\n') {
        return text.size() < size ? readFailed : unreadable;
    }
    InterruptedSaveNote note;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const bool named = std::none_of(line.begin(), line.end(), [](char c) {
            return static_cast<unsigned char>(c) < 0x20 || c == '/' || c == '\\';
        });
        if (!named) {
            return unreadable;
        }
        note.ids.push_back(line);
    }
    return note;
}

inline void clearSaveInProgress(const std::string &backupDir)
{
    std::error_code ec;
    std::filesystem::remove(interruptedSaveNote(backupDir), ec);
}

}  // namespace seabass::infrastructure::backup
