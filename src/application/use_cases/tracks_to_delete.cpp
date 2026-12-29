// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/tracks_to_delete.hpp"

#include <algorithm>
#include <exception>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>

#include "application/path_key.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

namespace
{

// Whether every one of `spellings` opens a file in a folder that can be
// listed: what cannot be told is then which of two files, not where one is.
bool allThere(const std::vector<std::string> &spellings, infrastructure::paths::FolderNames &folders)
{
    try {
        return std::all_of(spellings.begin(), spellings.end(), [&folders](const std::string &spelling) {
            const auto path = pathFromUtf8(spelling);
            return infrastructure::lookAt(path).isFile() && folders.of(path.parent_path()).has_value();
        });
    } catch (const std::exception &) {
        return false;  // a path that is not UTF-8
    }
}

// tellFilesApart() for a delete, which also asks about files no library names.
std::vector<SpelledFile> tellApartToDelete(const std::vector<std::string> &spellings, const SameFile &same,
                                           infrastructure::paths::FolderNames &folders)
{
    const SameFile rowOf = [&folders](const std::string &rowFile, const std::string &file) {
        return infrastructure::paths::isRowOfFile(rowFile, file, folders);
    };
    return tellFilesApart(spellings, same ? same : rowOf, rowOf);
}

bool anyUnsure(const std::vector<SpelledFile> &told)
{
    return std::any_of(told.begin(), told.end(), [](const SpelledFile &one) { return one.unsure; });
}

// mayBeTwoFiles() of any library's paths that `told` takes for one file.
bool anyMayBeTwoFiles(const std::vector<std::vector<std::string>> &byLibrary, const std::vector<std::string> &spellings,
                      const std::vector<SpelledFile> &told, const SameFile &same, infrastructure::paths::FolderNames &folders)
{
    for (const std::vector<std::string> &paths : byLibrary) {
        std::map<std::size_t, std::vector<std::string>> byFile;
        for (const std::string &path : paths) {
            const auto at = std::find(spellings.begin(), spellings.end(), path);
            if (at != spellings.end()) {
                byFile[told[static_cast<std::size_t>(at - spellings.begin())].file].push_back(path);
            }
        }
        for (const auto &[file, ofFile] : byFile) {
            if (mayBeTwoFiles(ofFile, same, folders)) {
                return true;
            }
        }
    }
    return false;
}

// The key of each path the libraries name: one per file on the stick.
class FileKeys
{
public:
    FileKeys(const std::vector<domain::PlaylistCatalog> &catalogs, const SameFile &same, const std::function<void()> &stop)
    {
        std::unordered_map<std::string, std::vector<std::string>> spelled;
        infrastructure::NameListings namesListed;
        for (const domain::PlaylistCatalog &catalog : catalogs) {
            for (const domain::Track &row : catalog.tracks) {
                if (stop) {
                    stop();
                }
                if (row.filePath.empty() || m_keys.count(row.filePath) > 0) {
                    continue;
                }
                const std::string key = normalizedPathKey(row.filePath);
                m_keys.emplace(row.filePath, key);
                spelled[key].push_back(row.filePath);
                // One spelling is enough for this: a Mac may open another
                // file by it, or none (#477).
                if (const std::error_code trouble = infrastructure::nameTroubleAt(row.filePath, &namesListed)) {
                    const bool closed = infrastructure::cannotOpenByName(trouble);
                    m_unsure.emplace(key, Unsure{trouble == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Twins), closed});
                }
            }
        }
        // Each library's own paths of a key spelled in more than one way.
        std::unordered_map<std::string, std::vector<std::vector<std::string>>> byLibrary;
        for (std::size_t i = 0; i < catalogs.size(); ++i) {
            for (const domain::Track &row : catalogs[i].tracks) {
                if (row.filePath.empty()) {
                    continue;
                }
                const std::string &key = m_keys.at(row.filePath);
                if (spelled.at(key).size() > 1) {
                    auto &libraries = byLibrary[key];
                    libraries.resize(catalogs.size());
                    libraries[i].push_back(row.filePath);
                }
            }
        }
        infrastructure::paths::FolderNames folders;
        for (auto &[key, spellings] : spelled) {
            if (spellings.size() < 2 || m_unsure.count(key) > 0) {
                continue;
            }
            if (stop) {
                stop();
            }
            const std::vector<SpelledFile> told = tellApartToDelete(spellings, same, folders);
            if (anyUnsure(told) || anyMayBeTwoFiles(byLibrary[key], spellings, told, same, folders)) {
                m_unsure.emplace(key, Unsure{allThere(spellings, folders), false});
                continue;
            }
            bool several = false;
            for (std::size_t i = 0; i < spellings.size(); ++i) {
                // No path holds a line break.
                if (told[i].file > 0) {
                    m_keys[spellings[i]] = key + "\n" + std::to_string(told[i].file);
                    several = true;
                }
            }
            if (several) {
                m_several[key] = std::move(spellings);
            }
        }
    }

    std::string operator()(const std::string &path) const { return m_keys.at(path); }

    void mark(std::vector<domain::TrackInNoPlaylist> &tracks) const
    {
        for (domain::TrackInNoPlaylist &track : tracks) {
            const std::string &own = m_keys.at(track.filePath);
            if (const auto unsure = m_unsure.find(own); unsure != m_unsure.end()) {
                track.fileUnsure = true;
                track.twoFiles = unsure->second.twoFiles;
                track.cannotOpen = unsure->second.cannotOpen;
            }
            const auto several = m_several.find(own.substr(0, own.find('\n')));
            if (several == m_several.end()) {
                continue;
            }
            for (const std::string &spelling : several->second) {
                if (m_keys.at(spelling) != own) {
                    track.otherFiles.push_back(spelling);
                }
            }
        }
    }

private:
    std::unordered_map<std::string, std::string> m_keys;  // by path
    struct Unsure
    {
        bool twoFiles = false;  // allThere()
        bool cannotOpen = false;
    };
    std::map<std::string, Unsure> m_unsure;  // the keys in doubt
    std::map<std::string, std::vector<std::string>> m_several;  // the spellings of a key naming several files
};

}  // namespace

domain::NoPlaylistScan tracksInNoPlaylist(const std::vector<domain::PlaylistCatalog> &catalogs, const SameFile &same,
                                          const std::function<void()> &stop)
{
    const FileKeys keys(catalogs, same, stop);
    domain::NoPlaylistScan scan = domain::findTracksInNoPlaylist(catalogs, [&keys](const std::string &path) { return keys(path); });
    keys.mark(scan.tracks);
    return scan;
}

domain::PlaylistTracksDeletion playlistTracksDeletion(const std::vector<domain::PlaylistCatalog> &catalogs,
                                                      const std::string &playlist,
                                                      const std::vector<std::string> &leftAlone, const SameFile &same)
{
    const FileKeys keys(catalogs, same, {});
    domain::PlaylistTracksDeletion plan = domain::planPlaylistTracksDeletion(
        catalogs, [&keys](const std::string &path) { return keys(path); }, playlist, leftAlone);
    keys.mark(plan.going);
    const auto unsure = std::stable_partition(plan.going.begin(), plan.going.end(),
                                              [](const domain::TrackInNoPlaylist &track) { return !track.fileUnsure; });
    plan.unsure.assign(std::make_move_iterator(unsure), std::make_move_iterator(plan.going.end()));
    plan.going.erase(unsure, plan.going.end());
    return plan;
}

bool mayBeTwoFiles(const std::vector<std::string> &paths, const SameFile &same, infrastructure::paths::FolderNames &folders)
{
    for (std::size_t i = 0; i < paths.size(); ++i) {
        for (std::size_t j = i + 1; j < paths.size(); ++j) {
            if (domain::accentsWrittenOtherwise(paths[i], paths[j])
                && (same ? same(paths[i], paths[j]) : infrastructure::paths::sameFileOnStick(paths[i], paths[j], folders))
                       != std::optional<bool>(true)) {
                return true;
            }
        }
    }
    return false;
}

std::optional<std::vector<std::string>> spellingsOfOtherFiles(const std::string &path,
                                                              const std::vector<std::vector<std::string>> &spellings,
                                                              const SameFile &same, bool *twoFiles,
                                                              bool *cannotOpen, infrastructure::NameListings *listed,
                                                              infrastructure::paths::FolderNames *foldersSeen)
{
    std::vector<std::string> distinct{path};
    for (const std::vector<std::string> &library : spellings) {
        for (const std::string &spelling : library) {
            if (std::find(distinct.begin(), distinct.end(), spelling) == distinct.end()) {
                distinct.push_back(spelling);
            }
        }
    }
    infrastructure::NameListings ownListings;
    for (const std::string &spelling : distinct) {
        if (const std::error_code trouble = infrastructure::nameTroubleAt(spelling, listed ? listed : &ownListings)) {
            const bool closed = infrastructure::cannotOpenByName(trouble);
            if (twoFiles) {
                *twoFiles = trouble == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Twins);
            }
            if (cannotOpen) {
                *cannotOpen = closed;
            }
            return std::nullopt;
        }
    }
    std::vector<std::string> others;
    if (distinct.size() < 2) {
        return others;
    }
    infrastructure::paths::FolderNames ownFolders;
    infrastructure::paths::FolderNames &folders = foldersSeen ? *foldersSeen : ownFolders;
    const std::vector<SpelledFile> told = tellApartToDelete(distinct, same, folders);
    if (anyUnsure(told) || anyMayBeTwoFiles(spellings, distinct, told, same, folders)) {
        if (twoFiles) {
            *twoFiles = allThere(distinct, folders);
        }
        return std::nullopt;
    }
    for (std::size_t i = 1; i < distinct.size(); ++i) {
        if (told[i].file != told[0].file) {
            others.push_back(distinct[i]);
        }
    }
    return others;
}

}  // namespace seabass::application
