// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

namespace seabass::testing
{

// Hand-made playlists with the titles a reader gives, where the test named
// only a path: below the folder of the list that the path begins with, the
// longest one, else one title at the top level, "/" and all (#324).
template<class PlaylistInfo>
std::vector<PlaylistInfo> titled(std::vector<PlaylistInfo> playlists)
{
    const std::vector<PlaylistInfo> given = playlists;
    for (auto &playlist : playlists) {
        if (!playlist.titles.empty()) {
            continue;
        }
        std::string rest = playlist.path;
        while (true) {
            std::string above;
            for (const auto &folder : given) {
                if (folder.folder && folder.path.size() > above.size() && rest.starts_with(folder.path + "/")) {
                    above = folder.path;
                }
            }
            if (above.empty()) {
                break;
            }
            playlist.titles.insert(playlist.titles.begin(), rest.substr(above.size() + 1));
            rest = above;
        }
        playlist.titles.insert(playlist.titles.begin(), rest);
    }
    return playlists;
}

}  // namespace seabass::testing
