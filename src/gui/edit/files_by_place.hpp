// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "domain/stick_track_matching.hpp"
#include "domain/track.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::gui
{

// `file` relative to `root`, with forward slashes; empty when it is not
// under it. `file` may be spelled with the platform's own separators
// (a catalog's path is native): it is folded to generic first, the way
// std::filesystem does on this platform. A root may end in a slash (a
// drive's, "E:/"), as domain::stickPlaceKey takes it. A drive letter
// compares in either case, as Windows has it; nothing else does.
std::string placeUnder(const std::string &file, const std::string &root);

// `place` (relative, forward slashes) under `root`, a root ending in a
// slash or not.
std::string underRoot(const std::string &root, const std::string &place);

// A stick's files, one Track each (application::collapseCatalogRows), by
// application::normalizedPathKey(): more than one under a key where their
// names differ only in letter case or accent form (#435), which only such a
// key asks the stick about. `files` outlives this.
class FilesByPlace
{
public:
    explicit FilesByPlace(const std::vector<domain::Track> &files);

    const std::vector<domain::Track> &files() const { return m_files; }
    // Those sharing the key of `path`, as indices into files().
    const std::vector<std::size_t> &sharing(const std::string &path) const;
    // Whether any two share one.
    bool anyShared() const { return m_anyShared; }

    // Which of `atKey` (sharing one key) the path `spelled` on this stick
    // is: the one spelled alike, else the only one its folders say it is.
    // Never one whose rows the scan could not tell from another file's.
    std::optional<std::size_t> among(const std::vector<std::size_t> &atKey, const std::string &spelled);
    // The same of all that share its key, and one alone there is it.
    std::optional<std::size_t> of(const std::string &path);

    // A row whose file is gone names no file, and is not asked about. One
    // this Mac lists and cannot open is there (#477).
    static bool gone(const std::string &file);

private:
    const std::vector<domain::Track> &m_files;
    std::map<std::string, std::vector<std::size_t>> m_byKey;
    bool m_anyShared = false;
    infrastructure::paths::FolderNames m_folders;
};

// How domain::matchTracksAcrossSticks() asks about places spelled apart, from
// the tracks of A to those of B. Both, and the roots, outlive what is returned.
domain::PlaceSpellings placeSpellings(const FilesByPlace &a, const std::string &rootA, FilesByPlace &b,
                                      const std::string &rootB);

}  // namespace seabass::gui
