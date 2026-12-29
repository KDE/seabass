// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/engine_tag_marks.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

constexpr std::string_view Magic = "seabass-engine-my-tags";
constexpr std::int64_t Version = 1;

std::string escaped(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        default:
            out += c;
        }
    }
    return out;
}

// The fields of a line, unescaped. Throws on an escape nothing here writes.
std::vector<std::string> fieldsOf(std::string_view line)
{
    std::vector<std::string> fields(1);
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\t') {
            fields.emplace_back();
            continue;
        }
        if (line[i] != '\\') {
            fields.back() += line[i];
            continue;
        }
        const char next = i + 1 < line.size() ? line[++i] : '\0';
        switch (next) {
        case '\\':
            fields.back() += '\\';
            break;
        case 't':
            fields.back() += '\t';
            break;
        case 'n':
            fields.back() += '\n';
            break;
        case 'r':
            fields.back() += '\r';
            break;
        default:
            throw EngineTagMarksError("it has an escape Seabass does not write");
        }
    }
    return fields;
}

std::int64_t numberIn(const std::string &field)
{
    std::int64_t value = 0;
    const auto [end, failed] = std::from_chars(field.data(), field.data() + field.size(), value);
    if (failed != std::errc() || end != field.data() + field.size() || value < 0) {
        throw EngineTagMarksError("\"" + field + "\" in it is not a number");
    }
    return value;
}

domain::EngineTagMarks parsed(const std::string &text)
{
    using Role = domain::EngineTagList::Role;
    if (text.empty() || text.back() != '\n') {
        throw EngineTagMarksError("it is cut short");
    }
    domain::EngineTagMarks marks;
    bool first = true;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at);
        const auto fields = fieldsOf(std::string_view(text).substr(at, end - at));
        at = end + 1;
        if (first) {
            first = false;
            if (fields.size() < 2 || fields[0] != Magic) {
                throw EngineTagMarksError("it is not a list of My Tags playlists");
            }
            if (numberIn(fields[1]) != Version) {
                throw EngineTagMarksError("it is of version " + fields[1] + ", and this Seabass reads version "
                                          + std::to_string(Version));
            }
            if (fields.size() != 3) {
                throw EngineTagMarksError("its first line is not whole");
            }
            marks.libraryUuid = fields[2];
            continue;
        }
        if (fields.size() != 6 || (fields[0] != "r" && fields[0] != "c" && fields[0] != "t")) {
            throw EngineTagMarksError("it has a line Seabass does not write");
        }
        domain::EngineTagList list;
        list.role = fields[0] == "r" ? Role::Root : fields[0] == "c" ? Role::Category : Role::Tag;
        list.id = numberIn(fields[1]);
        list.parentId = numberIn(fields[2]);
        list.title = fields[3];
        list.tag = {fields[4], fields[5]};
        marks.lists.push_back(std::move(list));
    }
    return marks;
}

}  // namespace

domain::EngineTagMarks readEngineTagMarks(const fs::path &stickRoot)
{
    const fs::path file = paths::stickEngineMyTags(stickRoot);
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return {};
    }
    try {
        if (ec) {
            throw EngineTagMarksError(ec.message());
        }
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            throw EngineTagMarksError("it does not open");
        }
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // A read that stops early need not say so in bad().
        const auto size = fs::file_size(file, ec);
        if (in.bad() || ec || text.size() != size) {
            throw EngineTagMarksError("it did not read whole");
        }
        return parsed(text);
    } catch (const EngineTagMarksError &e) {
        throw EngineTagMarksError(pathToUtf8(file) + " could not be read: " + e.what());
    }
}

bool writeEngineTagMarks(const fs::path &stickRoot, const domain::EngineTagMarks &marks)
{
    using Role = domain::EngineTagList::Role;
    const fs::path file = paths::stickEngineMyTags(stickRoot);
    std::error_code ec;
    if (marks.lists.empty()) {
        fs::remove(file, ec);
        if (ec) {
            return false;
        }
        fsyncDirectoryContaining(pathToUtf8(file));
        return true;
    }
    std::string text = std::string(Magic) + '\t' + std::to_string(Version) + '\t' + escaped(marks.libraryUuid) + '\n';
    for (const domain::EngineTagList &list : marks.lists) {
        text += list.role == Role::Root ? 'r' : list.role == Role::Category ? 'c' : 't';
        text += '\t' + std::to_string(list.id) + '\t' + std::to_string(list.parentId) + '\t' + escaped(list.title) + '\t'
                + escaped(list.tag.category) + '\t' + escaped(list.tag.name) + '\n';
    }
    // The root as it is now: a stick pulled from here on is not made again on
    // the computer's own disk.
    if (!fs::is_directory(stickRoot, ec)) {
        return false;
    }
    const paths::FolderIdentity root = paths::folderIdentityOf(stickRoot);
    return paths::makeFolderOnStick(file.parent_path(), stickRoot, ec, &root)
           && writeFileDurablyAtomic(pathToUtf8(file), text);
}

}  // namespace seabass::infrastructure::local
