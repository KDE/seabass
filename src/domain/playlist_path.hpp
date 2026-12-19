// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace seabass::domain
{

// Which playlist: its titles from the top level down, the folders it lies
// in first. A title may hold a "/", so "A/B" at the top level and B in the
// folder A are two playlists that read the same; only the titles tell them
// apart (#324). There is no way to make one from a joined path, and none to
// take one apart: shown() is for the screen and the log.
class PlaylistPath
{
public:
    // Nothing for no titles, or an empty one among them: not a playlist.
    static std::optional<PlaylistPath> of(std::vector<std::string> titles)
    {
        if (titles.empty() || std::any_of(titles.begin(), titles.end(), [](const std::string &t) { return t.empty(); })) {
            return std::nullopt;
        }
        return PlaylistPath(std::move(titles));
    }

    const std::vector<std::string> &titles() const { return m_titles; }

    std::string shown() const
    {
        std::string joined;
        for (const std::string &title : m_titles) {
            joined += (joined.empty() ? "" : "/") + title;
        }
        return joined;
    }

    bool operator==(const PlaylistPath &) const = default;

private:
    explicit PlaylistPath(std::vector<std::string> titles) : m_titles(std::move(titles)) {}
    std::vector<std::string> m_titles;
};

}  // namespace seabass::domain
