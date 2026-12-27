// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/files_by_place.hpp"

#include <exception>
#include <filesystem>

#include "application/path_key.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

bool isDriveLetter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

char lowerAscii(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

}  // namespace

std::string placeUnder(const std::string &file, const std::string &root)
{
    if (root.empty()) {
        return {};
    }
    // A catalog spells its file paths with the platform's own separators
    // (backslashes on Windows, trackFilePathOnStick's make_preferred),
    // while the root here is generic. Fold the file's spelling the way
    // std::filesystem does on this platform, so both sides compare in one
    // spelling. On POSIX no separator is converted: a backslash is a file
    // name character and stays what it is (repeated slashes do collapse).
    const std::string f = pathToGenericUtf8(pathFromUtf8(file));
    const std::string base = root.back() == '/' ? root : root + "/";
    if (f.size() <= base.size()) {
        return {};
    }
    // "E:/" and "e:/" are one drive; the rest compares as it is.
    std::size_t from = 0;
    if (base.size() >= 2 && base[1] == ':' && isDriveLetter(base[0])) {
        if (f[1] != ':' || lowerAscii(f[0]) != lowerAscii(base[0])) {
            return {};
        }
        from = 2;
    }
    if (f.compare(from, base.size() - from, base, from) != 0) {
        return {};
    }
    return f.substr(base.size());
}

std::string underRoot(const std::string &root, const std::string &place)
{
    return (!root.empty() && root.back() == '/' ? root : root + "/") + place;
}

FilesByPlace::FilesByPlace(const std::vector<domain::Track> &files) : m_files(files)
{
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!files[i].filePath.empty()) {
            auto &atKey = m_byKey[application::normalizedPathKey(files[i].filePath)];
            atKey.push_back(i);
            m_anyShared = m_anyShared || atKey.size() > 1;
        }
    }
}

const std::vector<std::size_t> &FilesByPlace::sharing(const std::string &path) const
{
    static const std::vector<std::size_t> none;
    const auto found = m_byKey.find(application::normalizedPathKey(path));
    return found == m_byKey.end() ? none : found->second;
}

bool FilesByPlace::gone(const std::string &file)
{
    try {
        return infrastructure::lookAt(pathFromUtf8(file)).notThere() && !infrastructure::nameTroubleAt(file);
    } catch (const std::exception &) {
        return false;
    }
}

std::optional<std::size_t> FilesByPlace::among(const std::vector<std::size_t> &atKey, const std::string &spelled)
{
    std::vector<std::size_t> there;
    for (const std::size_t i : atKey) {
        if (!gone(m_files[i].filePath)) {
            there.push_back(i);
        }
    }
    for (const std::size_t i : there) {
        if (m_files[i].spellingUnsure) {
            return std::nullopt;
        }
    }
    for (const std::size_t i : there) {
        if (infrastructure::paths::spelledAlike(m_files[i].filePath, spelled)) {
            return i;
        }
    }
    // Asked of each file, the folders answer for the two names alone: a
    // third spelling that folds to both of a pair on a disk ignoring case
    // reads as each of them, so two such answers are no answer.
    std::optional<std::size_t> said;
    for (const std::size_t i : there) {
        if (infrastructure::paths::sameFileOnStick(m_files[i].filePath, spelled, m_folders) == std::optional<bool>(true)) {
            if (said) {
                return std::nullopt;
            }
            said = i;
        }
    }
    return said;
}

std::optional<std::size_t> FilesByPlace::of(const std::string &path)
{
    const std::vector<std::size_t> &atKey = sharing(path);
    return atKey.size() == 1 ? std::optional<std::size_t>(atKey.front()) : among(atKey, path);
}

domain::PlaceSpellings placeSpellings(const FilesByPlace &a, const std::string &rootA, FilesByPlace &b,
                                      const std::string &rootB)
{
    domain::PlaceSpellings spellings;
    spellings.alike = [&rootA, &rootB](const domain::Track &onA, const domain::Track &onB) {
        const std::string place = placeUnder(onA.filePath, rootA);
        return !place.empty() && place == placeUnder(onB.filePath, rootB);
    };
    spellings.pick = [&rootA, &rootB, &b](const domain::Track &onA,
                                          const std::vector<std::size_t> &atPlace) -> std::optional<std::size_t> {
        const std::string place = placeUnder(onA.filePath, rootA);
        if (place.empty()) {
            return std::nullopt;
        }
        return b.among(atPlace, underRoot(rootB, place));
    };
    spellings.gone = [](const domain::Track &onB) { return FilesByPlace::gone(onB.filePath); };
    // A's other files of a track's key: where it has any, B's one file
    // there is this track's only when spelled like it.
    spellings.siblings = [&a](const domain::Track &onA) {
        std::vector<const domain::Track *> others;
        for (const std::size_t i : a.sharing(onA.filePath)) {
            if (a.files()[i].filePath != onA.filePath) {
                others.push_back(&a.files()[i]);
            }
        }
        return others;
    };
    return spellings;
}

}  // namespace seabass::gui
