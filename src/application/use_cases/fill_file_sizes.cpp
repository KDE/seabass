// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/fill_file_sizes.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

std::optional<std::uint64_t> fileSizeOnDisk(const std::string &utf8Path)
{
    if (utf8Path.empty()) {
        return std::nullopt;
    }
    try {
        std::error_code ec;
        const auto onDisk = std::filesystem::file_size(pathFromUtf8(utf8Path), ec);
        if (!ec) {
            return static_cast<std::uint64_t>(onDisk);
        }
    } catch (const std::exception &) {
    }
    return std::nullopt;
}

void fillFileSizes(std::vector<domain::Track> &tracks, CancellationToken cancel, ProgressReporter &progress)
{
    std::unordered_map<std::string, std::uint64_t> sizeByPath;
    size_t checked = 0;
    // Announced, or the ticks land on whatever phase went before: a stat
    // per file over USB is seconds on a real stick, and it read as "busy".
    size_t toStat = 0;
    for (const auto &track : tracks) {
        toStat += track.fileSizeBytes == 0 && !track.filePath.empty() ? 1 : 0;
    }
    progress.start("Checking files", toStat);
    for (auto &track : tracks) {
        if (track.fileSizeBytes != 0 || track.filePath.empty()) {
            continue;
        }
        auto known = sizeByPath.find(track.filePath);
        if (known == sizeByPath.end()) {
            cancel.throwIfCancelled();
            known = sizeByPath.emplace(track.filePath, fileSizeOnDisk(track.filePath).value_or(0)).first;
        }
        track.fileSizeBytes = known->second;
        // A tick a row counted, a second row of a file already looked at
        // included: ticking only the files ended the pass short of its
        // own count, and a bar laid out by the count jumped at the end.
        progress.tick(++checked);
    }
}

namespace
{

// Covers that are only in a browsed stick backup's archive (#226). The
// backup is looked for once: after that every cover is asked of it. While
// none is found, once per folder covers are named in.
class BackupCovers
{
public:
    bool holds(const std::filesystem::path &cover)
    {
        if (!m_root && m_askedFolders.insert(cover.parent_path()).second) {
            m_root = infrastructure::local::BrowsedBackupRoot::atOrAbove(cover.parent_path());
        }
        return m_root && m_root->entryFor(cover);
    }

private:
    std::optional<infrastructure::local::BrowsedBackupRoot> m_root;
    std::set<std::filesystem::path> m_askedFolders;
};

// dropMissingArtwork() over the rows `checked` accepts; the others keep
// their artworkPath untouched.
template <typename Checked>
void dropMissingArtworkWhere(std::vector<domain::Track> &tracks, const CancellationToken &cancel,
                             ProgressReporter &progress, Checked checked)
{
    std::unordered_map<std::string, bool> presentByPath;
    BackupCovers backupCovers;
    size_t looked = 0;
    size_t toLook = 0;
    for (const auto &track : tracks) {
        toLook += !track.artworkPath.empty() && checked(track) ? 1 : 0;
    }
    progress.start("Checking cover files", toLook);
    for (auto &track : tracks) {
        if (track.artworkPath.empty() || !checked(track)) {
            continue;
        }
        auto known = presentByPath.find(track.artworkPath);
        if (known == presentByPath.end()) {
            cancel.throwIfCancelled();
            bool present = false;
            try {
                std::error_code ec;
                const std::filesystem::path cover = pathFromUtf8(track.artworkPath);
                present = std::filesystem::exists(cover, ec) || backupCovers.holds(cover);
            } catch (const std::exception &) {
            }
            known = presentByPath.emplace(track.artworkPath, present).first;
        }
        progress.tick(++looked);  // a row counted, as in fillFileSizes()
        if (!known->second) {
            track.artworkPath.clear();
        }
    }
}

}  // namespace

void dropMissingArtwork(std::vector<domain::Track> &tracks, CancellationToken cancel, ProgressReporter &progress)
{
    dropMissingArtworkWhere(tracks, cancel, progress, [](const domain::Track &) { return true; });
}

void completeTracks(std::vector<domain::Track> &tracks, CancellationToken cancel, ProgressReporter &progress)
{
    fillFileSizes(tracks, cancel, progress);
    dropMissingArtworkWhere(tracks, cancel, progress, [](const domain::Track &track) {
        return track.format != "rekordbox";
    });
}

}  // namespace seabass::application
