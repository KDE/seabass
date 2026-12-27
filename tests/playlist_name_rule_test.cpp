// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The one rule every place that makes or brings in a playlist name asks
// (#512): the same name (an accent stored another way counts as the same),
// the same but for capitals, or another name.
#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "application/playlist_name_rule.hpp"

using seabass::application::comparePlaylistNames;
using seabass::application::comparePlaylistTitles;
using seabass::application::PlaylistNameMatch;
using seabass::application::playlistNameKey;

int main()
{
    const std::string composed = "Caf\u00e9";    // "é" as one code point
    const std::string decomposed = "Cafe\u0301";  // "e" and a combining acute, as a Mac stores it
    assert(composed != decomposed);

    assert(comparePlaylistNames("House", "House") == PlaylistNameMatch::Same);
    assert(comparePlaylistNames(composed, decomposed) == PlaylistNameMatch::Same);
    assert(comparePlaylistNames(decomposed, composed) == PlaylistNameMatch::Same);
    assert(playlistNameKey(composed) == playlistNameKey(decomposed));
    std::cout << "an accent stored another way is the same name OK\n";

    assert(comparePlaylistNames("House", "house") == PlaylistNameMatch::SameButCapitals);
    assert(comparePlaylistNames("CAF\u00c9", decomposed) == PlaylistNameMatch::SameButCapitals);
    assert(comparePlaylistNames("\u00d6l", "\u00f6l") == PlaylistNameMatch::SameButCapitals);
    assert(playlistNameKey("House") != playlistNameKey("house"));
    std::cout << "capitals only are told apart, and said OK\n";

    assert(comparePlaylistNames("House", "House ") == PlaylistNameMatch::Different);
    assert(comparePlaylistNames("Cafe", composed) == PlaylistNameMatch::Different);
    assert(comparePlaylistNames("Techno", "House") == PlaylistNameMatch::Different);
    assert(comparePlaylistNames("", "x") == PlaylistNameMatch::Different);
    std::cout << "another name stays another OK\n";

    assert(comparePlaylistTitles({"Sets", composed}, {"Sets", decomposed}) == PlaylistNameMatch::Same);
    assert(comparePlaylistTitles({"sets", composed}, {"Sets", decomposed}) == PlaylistNameMatch::SameButCapitals);
    assert(comparePlaylistTitles({"Sets", composed}, {composed}) == PlaylistNameMatch::Different);
    // A title holding a "/" is one title, never two.
    assert(comparePlaylistTitles({"AC/DC"}, {"AC", "DC"}) == PlaylistNameMatch::Different);
    std::cout << "titles from the top level down, each by the rule OK\n";
    return 0;
}
