// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/playlist_name_rule.hpp"

#include "application/path_key.hpp"

namespace seabass::application
{

std::string playlistNameKey(std::string_view name)
{
    return composedPathSpelling(std::string(name));
}

PlaylistNameMatch comparePlaylistNames(std::string_view a, std::string_view b)
{
    if (a == b) {
        return PlaylistNameMatch::Same;
    }
    const std::string ak = playlistNameKey(a);
    const std::string bk = playlistNameKey(b);
    if (ak == bk) {
        return PlaylistNameMatch::Same;
    }
    return foldedText(ak) == foldedText(bk) ? PlaylistNameMatch::SameButCapitals : PlaylistNameMatch::Different;
}

PlaylistNameMatch comparePlaylistTitles(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    if (a.size() != b.size()) {
        return PlaylistNameMatch::Different;
    }
    PlaylistNameMatch worst = PlaylistNameMatch::Same;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const PlaylistNameMatch match = comparePlaylistNames(a[i], b[i]);
        if (match == PlaylistNameMatch::Different) {
            return match;
        }
        if (match == PlaylistNameMatch::SameButCapitals) {
            worst = match;
        }
    }
    return worst;
}

}  // namespace seabass::application
