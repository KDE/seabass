// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "engine_folder_marks.hpp"

#include <fstream>
#include <iterator>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// The first line of every store this build writes: the format name and
// its version, so a later build can refuse a file it does not read
// instead of taking its lines for marks.
constexpr const char *FormatHeader = "seabass-engine-folder-marks";
constexpr int FormatVersion = 1;

std::string headerLine()
{
    return std::string(FormatHeader) + '\t' + std::to_string(FormatVersion);
}

// A title goes on one line, last: '\n' and '\r' are escaped, and the
// backslash itself first, so the line splits back into the fields the
// way it was written.
std::string escapeTitle(const std::string &title)
{
    std::string out;
    out.reserve(title.size());
    for (const char c : title) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else {
            out += c;
        }
    }
    return out;
}

std::string unescapeTitle(const std::string &escaped)
{
    std::string out;
    out.reserve(escaped.size());
    for (std::size_t i = 0; i < escaped.size(); ++i) {
        if (escaped[i] == '\\' && i + 1 < escaped.size()) {
            const char next = escaped[++i];
            if (next == 'n') {
                out += '\n';
                continue;
            }
            if (next == 'r') {
                out += '\r';
                continue;
            }
            if (next == '\\') {
                out += '\\';
                continue;
            }
            // An escape this build does not write: the line is not one of
            // ours, and the caller treats the file as not in the format.
            throw EngineFolderMarksError("bad escape in a folder-marks line");
        }
        out += escaped[i];
    }
    return out;
}

std::string markLine(const EngineFolderMark &mark)
{
    return mark.libraryUuid + ':' + std::to_string(mark.playlistId) + ':' + std::to_string(mark.parentListId) + ':'
           + escapeTitle(mark.title);
}

// "<libraryUuid>:<playlistId>:<parentListId>:<title>", split from the
// left: the uuid holds no ':', the two ids are numbers, the title is the
// rest and may hold ':'. Throws EngineFolderMarksError on a line that is
// not one of ours.
EngineFolderMark parseMarkLine(const std::string &line, const fs::path &file)
{
    const std::size_t first = line.find(':');
    const std::size_t second = first == std::string::npos ? std::string::npos : line.find(':', first + 1);
    const std::size_t third = second == std::string::npos ? std::string::npos : line.find(':', second + 1);
    if (first == std::string::npos || second == std::string::npos || third == std::string::npos) {
        throw EngineFolderMarksError("a line of " + pathToUtf8(file) + " is not a folder mark: \"" + line + "\"");
    }
    EngineFolderMark mark;
    mark.libraryUuid = line.substr(0, first);
    try {
        mark.playlistId = std::stoll(line.substr(first + 1, second - first - 1));
        mark.parentListId = std::stoll(line.substr(second + 1, third - second - 1));
    } catch (const std::exception &) {
        throw EngineFolderMarksError("a line of " + pathToUtf8(file) + " has no playlist id: \"" + line + "\"");
    }
    mark.title = unescapeTitle(line.substr(third + 1));
    if (mark.libraryUuid.empty() || mark.playlistId <= 0) {
        throw EngineFolderMarksError("a line of " + pathToUtf8(file) + " is not a folder mark: \"" + line + "\"");
    }
    return mark;
}

}  // namespace

std::string EngineFolderMark::entityUuid() const
{
    return enginePlaylistEntityUuid(libraryUuid, playlistId);
}

bool EngineFolderMark::operator<(const EngineFolderMark &o) const
{
    return std::tie(libraryUuid, playlistId, parentListId, title)
           < std::tie(o.libraryUuid, o.playlistId, o.parentListId, o.title);
}

bool EngineFolderMark::operator==(const EngineFolderMark &o) const
{
    return libraryUuid == o.libraryUuid && playlistId == o.playlistId && parentListId == o.parentListId
           && title == o.title;
}

std::string enginePlaylistEntityUuid(const std::string &libraryUuid, std::int64_t playlistId)
{
    return libraryUuid + ":" + std::to_string(playlistId);
}

fs::path engineFolderMarksFile(const fs::path &stickRoot, const std::string &libraryUuid)
{
    return paths::stickEngineFolderMarksDir(stickRoot) / (libraryUuid + ".tsv");
}

std::set<EngineFolderMark> readEngineFolderMarks(const fs::path &stickRoot, const std::string &libraryUuid)
{
    std::set<EngineFolderMark> marks;
    if (libraryUuid.empty()) {
        return marks;
    }
    std::error_code ec;
    const fs::path file = engineFolderMarksFile(stickRoot, libraryUuid);
    if (!fs::is_regular_file(file, ec)) {
        // No file is not an error: an empty set. is_regular_file() sets
        // ec to ENOENT for a file that simply is not there; any other
        // failure is not "no file" -- say so rather than read nothing.
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
            throw EngineFolderMarksError("could not tell whether " + pathToUtf8(file)
                                          + " is there, to read the folder marks: " + ec.message());
        }
        return marks;
    }
    if (ec) {
        throw EngineFolderMarksError("could not tell whether " + pathToUtf8(file)
                                      + " is there, to read the folder marks: " + ec.message());
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        throw EngineFolderMarksError("could not open " + pathToUtf8(file) + " to read the folder marks");
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    // A read error never shows in bad() alone on every standard library:
    // compare the bytes read with the file's size too.
    if (in.bad() || text.size() != static_cast<std::size_t>(fs::file_size(file, ec)) || ec) {
        throw EngineFolderMarksError("could not read " + pathToUtf8(file) + " whole, to read the folder marks"
                                      + (ec ? std::string(": ") + ec.message() : std::string()));
    }
    if (text.empty()) {
        throw EngineFolderMarksError(pathToUtf8(file) + " is empty, so it is not a folder-marks file this build writes");
    }
    std::size_t at = 0;
    bool first = true;
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (first) {
            first = false;
            // The header and a tab, then the version: "seabass-engine-folder-marks"
            // alone (or with anything but a tab after it) is no header.
            if (line.rfind(std::string(FormatHeader) + '\t', 0) != 0) {
                throw EngineFolderMarksError(pathToUtf8(file) + " is not a folder-marks file this build writes "
                                              "(no format header); it holds \"" + line + "\"");
            }
            const std::string versionText = line.substr(std::string(FormatHeader).size() + 1);
            int version = 0;
            try {
                version = std::stoi(versionText);
            } catch (const std::exception &) {
                throw EngineFolderMarksError(pathToUtf8(file) + " has a folder-marks version this build cannot read: \""
                                              + line + "\"");
            }
            if (version > FormatVersion) {
                throw EngineFolderMarksError(pathToUtf8(file) + " is folder-marks version " + std::to_string(version)
                                              + ", newer than this build reads (" + std::to_string(FormatVersion)
                                              + "). Update Seabass, or move the file off the stick to let it be "
                                                "written again; the folders it marked read as playlists after that");
            }
        } else if (!line.empty()) {
            marks.insert(parseMarkLine(line, file));
        }
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    return marks;
}

std::set<EngineFolderMark> readEngineFolderMarksOrEmpty(const fs::path &stickRoot, const std::string &libraryUuid)
{
    try {
        return readEngineFolderMarks(stickRoot, libraryUuid);
    } catch (const std::exception &) {
        // Whatever the read throws (a filesystem_error, a bad_alloc on a
        // huge file as well as EngineFolderMarksError): no marks, so every
        // folder reads as a playlist, which is what Engine shows anyway.
        return {};
    }
}

bool writeEngineFolderMarks(const fs::path &stickRoot, const std::string &libraryUuid,
                            const std::set<EngineFolderMark> &marks, bool waitWhenOpen)
{
    if (libraryUuid.empty()) {
        return false;
    }
    const fs::path file = engineFolderMarksFile(stickRoot, libraryUuid);
    std::error_code ec;
    if (marks.empty()) {
        // No marks left: the file goes, so an empty library's store does
        // not linger. A folder Seabass cannot write to says so, and the
        // caller's copy stands. The removal is fsync'd into the folder
        // as well, so a pull right after cannot bring the file back.
        fs::remove(file, ec);
        if (ec) {
            return false;
        }
        fsyncDirectoryContaining(pathToUtf8(file));
        return true;
    }
    std::string text = headerLine();
    text += '\n';
    for (const EngineFolderMark &mark : marks) {
        text += markLine(mark);
        text += '\n';
    }
    fs::create_directories(file.parent_path(), ec);
    if (ec) {
        return false;
    }
    return writeFileDurablyAtomic(pathToUtf8(file), text,
                                  waitWhenOpen ? WhenOpen::Wait : WhenOpen::Fail);
}

}  // namespace seabass::infrastructure::local
