// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/playlist_tracks_children_file.hpp"

#include <charconv>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;
using stick_backup::escapeManifestField;
using stick_backup::unescapeManifestField;

constexpr std::string_view Magic = "seabass-playlist-tracks-children";

// A stick has a handful of these; this only stops a damaged file from
// taking the machine's memory with it.
constexpr std::uintmax_t MaxBytes = 4u * 1024u * 1024u;

bool knownFormat(std::string_view format)
{
    return format == "rekordbox" || format == "onelibrary";
}

std::optional<std::int64_t> positiveId(std::string_view text)
{
    std::int64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size() || value <= 0 || text.front() == '0') {
        return std::nullopt;
    }
    return value;
}

std::vector<std::string_view> fieldsOf(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) {
            return fields;
        }
        start = tab + 1;
    }
}

// Empty when the list can be written as it is.
std::string malformed(const domain::PlaylistTracksChildren &pairs)
{
    std::set<std::pair<std::string, std::int64_t>> folders;
    for (const auto &pair : pairs) {
        if (!knownFormat(pair.format)) {
            return "a pairing names the library \"" + pair.format + "\"";
        }
        if (pair.folderId <= 0 || pair.childId <= 0 || pair.engineId <= 0) {
            return "a pairing for \"" + pair.enginePath + "\" has an id that is not above 0";
        }
        if (!folders.emplace(pair.format, pair.folderId).second) {
            return "the " + pair.format + " folder " + std::to_string(pair.folderId) + " is paired twice";
        }
    }
    return {};
}

}  // namespace

std::string serializePlaylistTracksChildren(const domain::PlaylistTracksChildren &pairs)
{
    std::string text = std::string(Magic) + "\t" + std::to_string(PlaylistTracksChildrenFormatVersion) + "\n";
    for (const auto &pair : pairs) {
        text += pair.format + "\t" + std::to_string(pair.folderId) + "\t" + std::to_string(pair.childId) + "\t"
                + std::to_string(pair.engineId) + "\t" + escapeManifestField(pair.enginePath) + "\n";
    }
    return text;
}

std::optional<domain::PlaylistTracksChildren> readPlaylistTracksChildren(const fs::path &stickRoot, std::string *error)
{
    if (!error) {
        throw std::invalid_argument("readPlaylistTracksChildren: error is required");
    }
    error->clear();
    const fs::path file = paths::stickPlaylistTracksChildren(stickRoot);
    const std::string name = pathToUtf8(file);
    const auto refuse = [&](const std::string &why) -> std::optional<domain::PlaylistTracksChildren> {
        *error = name + ": " + why;
        return std::nullopt;
    };

    std::error_code ec;
    const auto status = fs::status(file, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return refuse("cannot be looked at (" + ec.message() + ")");
    }
    if (!fs::exists(status)) {
        return domain::PlaylistTracksChildren{};
    }
    if (!fs::is_regular_file(status)) {
        return refuse("is not a file");
    }
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return refuse("cannot be read (" + ec.message() + ")");
    }
    if (size > MaxBytes) {
        return refuse("is " + std::to_string(size) + " bytes, far more than it ever holds");
    }
    // Counted against the size: a prefix ending on a line would pass, and
    // the rest be dropped at the next save.
    std::string why;
    const std::optional<std::string> whole = infrastructure::readWholeFile(file, &why);
    if (!whole) {
        return refuse("cannot be read: " + why);
    }
    const std::string &text = *whole;
    if (text.empty() || text.back() != '\n') {
        return refuse("does not end with a newline: it was cut short");
    }

    domain::PlaylistTracksChildren pairs;
    std::size_t start = 0;
    int lineNumber = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        const std::string_view line(text.data() + start, end - start);
        start = end + 1;
        ++lineNumber;
        const std::string where = "line " + std::to_string(lineNumber) + ": ";
        const auto fields = fieldsOf(line);
        if (lineNumber == 1) {
            if (fields.size() != 2 || fields[0] != Magic) {
                return refuse("not a Seabass list of playlist track children");
            }
            if (fields[1] != std::to_string(PlaylistTracksChildrenFormatVersion)) {
                return refuse("format version " + std::string(fields[1]) + ", this Seabass reads "
                              + std::to_string(PlaylistTracksChildrenFormatVersion));
            }
            continue;
        }
        if (fields.size() != 5) {
            return refuse(where + "not five fields");
        }
        domain::PlaylistTracksChild pair;
        if (!knownFormat(fields[0])) {
            return refuse(where + "an unknown library \"" + std::string(fields[0]) + "\"");
        }
        pair.format = std::string(fields[0]);
        const auto folder = positiveId(fields[1]);
        const auto child = positiveId(fields[2]);
        const auto engine = positiveId(fields[3]);
        if (!folder || !child || !engine) {
            return refuse(where + "an id that is not a number above 0");
        }
        pair.folderId = *folder;
        pair.childId = *child;
        pair.engineId = *engine;
        const auto path = unescapeManifestField(fields[4]);
        if (!path) {
            return refuse(where + "a path with a bad escape");
        }
        pair.enginePath = *path;
        pairs.push_back(std::move(pair));
    }
    if (lineNumber == 0) {
        return refuse("no header");
    }
    if (const std::string why = malformed(pairs); !why.empty()) {
        return refuse(why);
    }
    return pairs;
}

bool writePlaylistTracksChildren(const fs::path &stickRoot, const domain::PlaylistTracksChildren &pairs,
                                 const std::function<void(const std::string &)> &beforeWrite, std::string *error)
{
    if (!beforeWrite) {
        throw std::invalid_argument("writePlaylistTracksChildren: beforeWrite is required");
    }
    if (!error) {
        throw std::invalid_argument("writePlaylistTracksChildren: error is required");
    }
    error->clear();
    if (const std::string why = malformed(pairs); !why.empty()) {
        *error = why;
        return false;
    }
    std::error_code ec;
    if (!fs::is_directory(stickRoot, ec)) {
        *error = pathToUtf8(stickRoot) + " is not a folder: the stick may have been unplugged or unmounted, so "
                                         "plug the stick in again and save once more";
        return false;
    }
    const fs::path file = paths::stickPlaylistTracksChildren(stickRoot);
    beforeWrite(pathToUtf8(file));
    fs::create_directories(file.parent_path(), ec);
    if (ec) {
        *error = "cannot create " + pathToUtf8(file.parent_path()) + " (" + ec.message() + ")";
        return false;
    }
    if (!writeFileDurablyAtomic(pathToUtf8(file), serializePlaylistTracksChildren(pairs))) {
        *error = "cannot write " + pathToUtf8(file);
        return false;
    }
    return true;
}

}  // namespace seabass::infrastructure::local
