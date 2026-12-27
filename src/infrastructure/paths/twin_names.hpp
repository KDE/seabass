// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/long_paths.hpp"

// A Mac's exFAT and FAT32 drivers open a name by its composed and its
// decomposed spelling alike, and list every name decomposed. So a name
// another computer stored decomposed is listed but cannot be opened, and
// beside a composed one it opens that one: removing, renaming or writing
// over it takes the other file (#478).

namespace seabass::infrastructure
{

enum class NameTrouble {
    Twins = 1,   // two entries of a folder are one name to this computer
    Unopenable,  // the folder lists it, and it cannot be opened
    Unread,      // not there, and a folder on the way could not be listed (nameTroubleAt())
};

inline const std::error_category &nameTroubleCategory()
{
    class Category : public std::error_category
    {
        const char *name() const noexcept override
        {
            return "seabass names";
        }
        std::string message(int trouble) const override
        {
            if (trouble == static_cast<int>(NameTrouble::Unread)) {
                return "a folder on the way to it could not be read, so whether it is there is not known. Check the stick, "
                       "then scan again";
            }
            return trouble == static_cast<int>(NameTrouble::Twins)
                ? "two names here differ only in how an accent is stored, and this Mac cannot tell them apart. "
                  "Rename one of them on a Windows or Linux computer, then run Library Health if a library lists it"
                : "this Mac cannot open it, although its folder lists it. Rename it on a Windows or Linux computer, "
                  "then run Library Health if a library lists it";
        }
    };
    static const Category category;
    return category;
}

inline std::error_code nameTroubleCode(NameTrouble trouble)
{
    return {static_cast<int>(trouble), nameTroubleCategory()};
}

// The folders troubleWithNames() has listed: a caller that asks about several
// paths at once passes one, and each folder is listed once. Not to be kept
// past a write.
struct NameListings
{
    struct Folder
    {
        std::error_code error;
        std::vector<std::pair<std::string, std::filesystem::path>> entries;  // folded name, name
        std::vector<std::filesystem::path> twice;                            // listed twice byte for byte
    };
    std::map<std::filesystem::path, Folder> folders;

    static std::string bytes(const std::filesystem::path &part)
    {
        const std::u8string u8 = part.u8string();
        return std::string(u8.begin(), u8.end());
    }

    const Folder &of(const std::filesystem::path &folder)
    {
        const auto [at, added] = folders.try_emplace(folder);
        Folder &listed = at->second;
        if (added) {
            std::set<std::string> seen;
            const std::filesystem::path open = folder.empty() ? std::filesystem::path(".") : folder;
            for (std::filesystem::directory_iterator it(longPathSafe(open), listed.error), end;
                 !listed.error && it != end; it.increment(listed.error)) {
                const std::filesystem::path name = it->path().filename();
                const std::string utf8 = bytes(name);
                listed.entries.emplace_back(application::foldedText(utf8), name);
                if (!seen.insert(utf8).second) {
                    listed.twice.push_back(name);
                }
            }
        }
        return listed;
    }
};

// Looks at each accented name along `path`, folders too: nothing when a write
// to `path` reaches what it names (or nothing is there), a NameTrouble when
// this computer cannot be sure of that, and the listing's own error when a
// folder could not be read. Where two spellings are two files (Linux,
// Windows), two such files are no trouble.
inline std::error_code troubleWithNames(const std::filesystem::path &path, NameListings *listings = nullptr)
{
    namespace fs = std::filesystem;
    NameListings own;
    NameListings &seen = listings ? *listings : own;
    fs::path walked;
    for (const fs::path &part : path) {
        const fs::path parent = walked;
        walked /= part;
        const std::string name = NameListings::bytes(part);
        if (std::none_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            continue;
        }
        const NameListings::Folder &folder = seen.of(parent);
        if (folder.error == std::errc::no_such_file_or_directory || folder.error == std::errc::not_a_directory) {
            return {};
        }
        if (folder.error == std::errc::permission_denied || folder.error == std::errc::operation_not_permitted) {
            continue;  // a folder on the way this program may pass but not list
        }
        if (folder.error) {
            return folder.error;
        }
        const auto same = [](const fs::path &a, const fs::path &b) {
            std::error_code sameEc;
            return fs::equivalent(longPathSafe(a), longPathSafe(b), sameEc) || sameEc;
        };
        const auto missing = [](const fs::path &entry) {
            std::error_code statusEc;
            return fs::symlink_status(longPathSafe(entry), statusEc).type() == fs::file_type::not_found;
        };
        const bool here = !missing(walked);
        const std::string folded = application::foldedText(name);
        // Listed twice byte for byte: needs no folding, so this also holds for
        // names foldedText() does not compose. A compare that fails says
        // nothing about a name that is not there and is another one.
        for (const fs::path &entry : folder.twice) {
            std::error_code sameEc;
            if (fs::equivalent(longPathSafe(walked), longPathSafe(parent / entry), sameEc)
                || (sameEc && (here || application::foldedText(NameListings::bytes(entry)) == folded))) {
                return nameTroubleCode(NameTrouble::Twins);
            }
        }
        std::vector<fs::path> alike;
        for (const auto &[entryFolded, entry] : folder.entries) {
            if (entryFolded == folded) {
                alike.push_back(parent / entry);
            }
        }
        // Spelled two ways, and one file behind them.
        for (std::size_t i = 0; i < alike.size(); ++i) {
            for (std::size_t j = i + 1; j < alike.size(); ++j) {
                if (same(alike[i], alike[j])) {
                    return nameTroubleCode(NameTrouble::Twins);
                }
            }
        }
        if (alike.empty()) {
            if (!here) {
                return {};  // not there, and nothing below it either
            }
            continue;  // there under a name foldedText() does not join: look below it
        }
        if (!here && std::any_of(alike.begin(), alike.end(), missing)) {
            return nameTroubleCode(NameTrouble::Unopenable);
        }
    }
    return {};
}

}  // namespace seabass::infrastructure
