// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/not_read_note.hpp"

#include <charconv>

#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace
{

constexpr std::string_view Start = "seabass-not-read\t1\t";
constexpr std::string_view End = "end";

}  // namespace

bool NotReadNote::names(std::string_view path) const
{
    for (const std::string &file : files) {
        if (file == path) {
            return true;
        }
    }
    for (const std::string &place : places) {
        if (place.empty() || path == place || (path.starts_with(place) && path[place.size()] == '/')) {
            return true;
        }
    }
    return false;
}

std::string serializeNotReadNote(const NotReadNote &note)
{
    std::string out(Start);
    out += std::to_string(note.createdAtUnix);
    out += '\n';
    for (const std::string &file : note.files) {
        out += "file\t" + escapeManifestField(file) + '\n';
    }
    for (const std::string &place : note.places) {
        out += "place\t" + escapeManifestField(place) + '\n';
    }
    out += End;
    out += '\n';
    return out;
}

std::optional<NotReadNote> parseNotReadNote(std::string_view text)
{
    // At the start of a line: a path in the text above cannot start one.
    const std::string startLine = "\n" + std::string(Start);
    std::size_t at = 0;
    if (!text.starts_with(Start)) {
        at = text.find(startLine);
        if (at == std::string_view::npos) {
            return std::nullopt;
        }
        ++at;
    }
    // Only one note: a second start line is not a note this build wrote.
    if (text.find(startLine, at) != std::string_view::npos) {
        return std::nullopt;
    }
    NotReadNote note;
    bool first = true;
    while (at < text.size()) {
        const std::size_t lineEnd = text.find('\n', at);
        if (lineEnd == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view line = text.substr(at, lineEnd - at);
        at = lineEnd + 1;
        if (first) {
            first = false;
            const std::string_view time = line.substr(Start.size());
            // charconv-ok: createdAtUnix is a std::int64_t (no_float_charconv_test cannot see a member's type)
            const auto parsed = std::from_chars(time.data(), time.data() + time.size(), note.createdAtUnix);
            if (time.empty() || parsed.ec != std::errc() || parsed.ptr != time.data() + time.size()) {
                return std::nullopt;
            }
            continue;
        }
        if (line == End) {
            return note;
        }
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view kind = line.substr(0, tab);
        const std::string_view escaped = line.substr(tab + 1);
        const std::optional<std::string> path = unescapeManifestField(escaped);
        if (escaped.find('\t') != std::string_view::npos || !path || (kind != "file" && kind != "place") || (kind == "file" && path->empty())) {
            return std::nullopt;
        }
        (kind == "file" ? note.files : note.places).push_back(*path);
    }
    return std::nullopt;  // no end line: cut short
}

std::optional<NotReadNote> notReadNoteOf(const Zip64Reader &reader, const BackupManifest &manifest)
{
    if (manifest.status != BackupStatus::PartialSkipped || manifest.wholeLibraryFrom()) {
        return std::nullopt;
    }
    const std::optional<std::size_t> index = reader.findEntry(SalvageLogEntryName);
    if (!index || reader.entries()[*index].mtimeUnix != manifest.createdAtUnix) {
        return std::nullopt;
    }
    std::optional<NotReadNote> note;
    try {
        note = parseNotReadNote(reader.readEntryToString(*index));
    } catch (const std::exception &) {
        return std::nullopt;  // a damaged entry: no note
    }
    if (!note || note->createdAtUnix != manifest.createdAtUnix) {
        return std::nullopt;
    }
    return note;
}

}  // namespace seabass::infrastructure::stick_backup
