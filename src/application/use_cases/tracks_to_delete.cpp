// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/tracks_to_delete.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

#include "application/path_key.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::application
{

namespace
{

// The key of each path the libraries name: one per file on the stick.
class FileKeys
{
public:
    FileKeys(const std::vector<domain::PlaylistCatalog> &catalogs, const SameFile &same, const std::function<void()> &stop)
    {
        std::unordered_map<std::string, std::vector<std::string>> spelled;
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
            }
        }
        infrastructure::paths::FolderNames folders;
        const SameFile rowOf = [&folders](const std::string &rowFile, const std::string &file) {
            return infrastructure::paths::isRowOfFile(rowFile, file, folders);
        };
        const SameFile sameFile = same ? same : rowOf;
        for (auto &[key, spellings] : spelled) {
            if (spellings.size() < 2) {
                continue;
            }
            if (stop) {
                stop();
            }
            const std::vector<SpelledFile> told = tellFilesApart(spellings, sameFile, rowOf);
            if (std::any_of(told.begin(), told.end(), [](const SpelledFile &one) { return one.unsure; })) {
                m_unsure.insert(key);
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
            track.fileUnsure = m_unsure.count(own) > 0;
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
    std::set<std::string> m_unsure;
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

}  // namespace seabass::application
