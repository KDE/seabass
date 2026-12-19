// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The names a picker has for playlists: the path, and the place only for
// two that read the same (#324); and that each name finds its playlist.

#include <cassert>
#include <iostream>

#include "domain/playlist_names.hpp"
#include "domain/track_scope.hpp"

using namespace seabass::domain;

namespace
{

using Titles = std::vector<std::string>;

PlaylistMembership in(std::string path, Titles titles)
{
    return {std::move(path), 0, 0, std::move(titles)};
}

Track holding(const std::string &id, PlaylistMembership membership)
{
    Track track;
    track.sourceId = id;
    track.playlists = {std::move(membership)};
    return track;
}

}  // namespace

int main()
{
    const PlaylistMembership nested = in("A/B", {"A", "B"});
    const PlaylistMembership topLevel = in("A/B", {"A/B"});
    {
        PlaylistNames rekordbox;
        rekordbox.count(nested);
        rekordbox.count(nested);
        rekordbox.count(in("A/C", {"A", "C"}));
        assert((rekordbox.counts() == std::map<std::string, int>{{"A/B", 2}, {"A/C", 1}}));

        // The other is in the other library.
        PlaylistNames engine;
        engine.count(topLevel);
        engine.count(in("A/C", {"A", "C"}));
        engine.count(in("A/C", {"A", "C"}));
        rekordbox.merge(engine);
        assert((rekordbox.counts()
                == std::map<std::string, int>{{"A/B (B in A)", 2}, {"A/B (top level)", 1}, {"A/C", 2}}));
        assert(rekordbox.of(nested) == "A/B (B in A)" && rekordbox.of(in("A/C", {"A", "C"})) == "A/C");
        std::cout << "case 1 (the place only where two read the same) OK\n";
    }
    {
        // One path, three levels: every way to come by it has its own name.
        PlaylistNames names;
        for (const Titles &titles : {Titles{"A", "B", "C"}, {"A/B", "C"}, {"A", "B/C"}, {"A/B/C"}}) {
            names.count(in("A/B/C", titles));
        }
        assert(names.counts().size() == 4);
        std::cout << "case 2 (four playlists of one path, four names) OK\n";
    }
    {
        // Said in words, each is told from the others too (#324): C is in B
        // in A, or in a folder called "A/B".
        assert(playlistPlace({"A", "B", "C"}) == "\"C\" in the folder \"B\" in \"A\"");
        assert(playlistPlace({"A/B", "C"}) == "\"C\" in the folder \"A/B\"");
        std::cout << "case 2b (places in words) OK\n";
    }
    {
        // A track's names: without titles under neither of two, or its path
        // would be listed beside them and stand for both.
        PlaylistNames names;
        names.count(nested);
        assert((names.named({in("A/B", {})}) == std::set<std::string>{"A/B"}));
        names.count(topLevel);
        names.count(in("A/B", {}));
        assert((names.named({in("A/B", {}), nested}) == std::set<std::string>{"A/B (B in A)"}));
        std::cout << "case 2c (a track's names) OK\n";
    }
    {
        // Titles not known: of the one playlist there is, or of neither.
        PlaylistNames names;
        names.count(in("A/B", {}));
        names.count(nested);
        assert((names.counts() == std::map<std::string, int>{{"A/B", 1}}));
        names.count(topLevel);
        assert((names.counts() == std::map<std::string, int>{{"A/B (B in A)", 1}, {"A/B (top level)", 1}}));
        std::cout << "case 3 (titles not known) OK\n";
    }
    {
        // Each name finds its own tracks and is never in doubt; the path
        // alone is.
        const std::vector<Track> tracks = {holding("1", nested), holding("2", topLevel), holding("3", in("A/B", {}))};
        for (const auto &[name, id] :
             std::map<std::string, std::string>{{"A/B (B in A)", "1"}, {"A/B (top level)", "2"}}) {
            TrackScope scope = TrackScope::playlist(name);
            scope.see(tracks);
            assert(!scope.ambiguous());
            const auto found = filterByScope(tracks, scope);
            assert(found.size() == 1 && found[0].sourceId == id);
        }
        TrackScope path = TrackScope::playlist("A/B");
        path.see(tracks);
        assert(path.ambiguous());
        assert(playlistPlace(path.playlistChoice().each().at(0)) == "\"B\" in the folder \"A\"");
        assert(playlistPlace(path.playlistChoice().each().at(1)) == "\"A/B\" at the top level");

        // A playlist really called that, beside the one it would mean.
        const std::vector<Track> called = {holding("1", nested), holding("4", in("A/B (B in A)", {"A/B (B in A)"}))};
        TrackScope either = TrackScope::playlist("A/B (B in A)");
        either.see(called);
        assert(either.ambiguous());
        std::cout << "case 4 (a name finds its playlist) OK\n";
    }
    return 0;
}
