// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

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
//
// `writtenSince`: something else was written on the stick after that save, and
// finished (`seabass-cli --force`, #603). Said by an empty line at the end: every
// Seabass so far passes over one, where any other line would be a record that is
// not there, and its Undo Last Save would refuse.
inline bool noteSaveInProgress(const std::string &backupDir, const std::vector<std::string> &recordIds, bool writtenSince = false)
{
    std::string text;
    for (const std::string &id : recordIds) {
        text += id;
        text += '\n';
    }
    if (writtenSince) {
        text += '\n';
    }
    return writeFileDurablyAtomic(pathToUtf8(interruptedSaveNote(backupDir)), text);
}

// What the note says. No note means no save is unfinished. One that is
// there and cannot be read, or does not hold what noteSaveInProgress()
// writes, says nothing either way: never take it for none.
struct InterruptedSaveNote
{
    bool unreadable = false;
    // Then also: an I/O error, rather than something else in its place.
    bool readFailed = false;
    // Something else was written after the save it names (noteSaveInProgress()).
    bool writtenSince = false;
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
    const InterruptedSaveNote unreadable{true, false, false, {}};
    const InterruptedSaveNote readFailed{true, true, false, {}};
    if (unreadableForTesting(pathToUtf8(path))) {
        return readFailed;
    }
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
            note.writtenSince = true;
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

// Whose the note is, for a session that has the records of a save that did
// not finish. The pull that cut the save off can take the note too, damage
// it, or leave an older version of it, which names fewer of them (#542). So
// only a note naming another save alone tells that the stick was saved to
// since: a save in Seabass names its own records and no others. Without one,
// only the files can tell. (`seabass-cli --force` names the earlier save's
// before its own.)
enum class NoteNames
{
    Ours,         // one of `ours` at least; `othersToo` says whether it names
                  // more, or says that something was written since
    Another,      // none of `ours`, and a record that is on the stick
    Gone,         // no note
    Damaged,      // something is there, but no note any more
    NotReadable,  // an I/O error: it may read later
};

// Text that is no record's name is what is left of a note, not a save.
inline bool notedRecordIsThere(const std::string &backupDir, const std::string &id)
{
    std::error_code ec;
    return !id.starts_with('.') && id.find(':') == std::string::npos
        && std::filesystem::is_directory(pathFromUtf8(backupDir) / pathFromUtf8(id), ec);
}

inline NoteNames whatTheNoteNames(const std::string &backupDir, const std::set<std::string> &ours, bool *othersToo = nullptr)
{
    const InterruptedSaveNote note = readInterruptedSaveNote(backupDir);
    if (note.unreadable) {
        return note.readFailed ? NoteNames::NotReadable : NoteNames::Damaged;
    }
    if (note.ids.empty()) {
        return NoteNames::Gone;
    }
    const auto isOurs = [&ours](const std::string &id) { return ours.contains(id); };
    if (std::any_of(note.ids.begin(), note.ids.end(), isOurs)) {
        if (othersToo) {
            *othersToo = note.writtenSince || !std::all_of(note.ids.begin(), note.ids.end(), isOurs);
        }
        return NoteNames::Ours;
    }
    const bool another = std::any_of(note.ids.begin(), note.ids.end(),
                                     [&backupDir](const std::string &id) { return notedRecordIsThere(backupDir, id); });
    return another ? NoteNames::Another : NoteNames::Damaged;
}

// The ids of a note that reads; none for one that does not.
inline std::vector<std::string> interruptedSaveRecords(const std::string &backupDir)
{
    return readInterruptedSaveNote(backupDir).ids;
}

inline void clearSaveInProgress(const std::string &backupDir)
{
    std::error_code ec;
    std::filesystem::remove(interruptedSaveNote(backupDir), ec);
}

}  // namespace seabass::infrastructure::backup
