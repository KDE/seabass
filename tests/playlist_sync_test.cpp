// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Playlists that differ between the libraries on one stick, and what
// matching them to one library would add and remove.

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "domain/playlist_sync.hpp"

using namespace seabass::domain;

namespace
{

Track row(std::string format, std::string id, std::string file, std::vector<std::string> playlists)
{
    Track t;
    t.format = std::move(format);
    t.sourceId = std::move(id);
    t.filePath = "/stick/Contents/" + file;
    t.title = file;
    for (auto &name : playlists) {
        t.playlists.push_back({name, -1});
    }
    return t;
}

std::string key(const std::string &path)
{
    return path;
}

}  // namespace

int main()
{
    // rekordbox and OneLibrary agree; Engine's "Peak" lacks b.mp3 and
    // holds c.mp3, which the others list but leave out of "Peak". d.mp3
    // is only in Engine: a library difference, not a playlist one.
    const std::vector<PlaylistCatalog> catalogs = {
        {"rekordbox", {row("rekordbox", "1", "a.mp3", {"Peak"}), row("rekordbox", "2", "b.mp3", {"Peak"}),
                       row("rekordbox", "3", "c.mp3", {})}},
        {"onelibrary", {row("onelibrary", "11", "a.mp3", {"Peak"}), row("onelibrary", "12", "b.mp3", {"Peak"}),
                        row("onelibrary", "13", "c.mp3", {})}},
        {"engine", {row("engine", "21", "a.mp3", {"Peak", "Warmup"}), row("engine", "22", "b.mp3", {}),
                    row("engine", "23", "c.mp3", {"Peak"}), row("engine", "24", "d.mp3", {"Peak"})}},
    };
    const auto differences = findPlaylistDifferences(catalogs, key);
    assert(differences.size() == 2);
    const PlaylistDifference &peak = differences[0];
    assert(peak.name == "Peak" && !peak.missingSomewhere());
    const PlaylistSide *engine = peak.side("engine");
    assert(engine && engine->members == 3);
    assert(engine->lacking.size() == 1 && engine->lacking[0].sourceId == "22" && "b.mp3, Engine's own row");
    assert(engine->extra.size() == 1 && engine->extra[0].sourceId == "23" && "c.mp3");
    assert(engine->notInEveryLibrary == 1 && "d.mp3 is only in Engine");
    const PlaylistSide *rekordbox = peak.side("rekordbox");
    assert(rekordbox && rekordbox->lacking.size() == 1 && rekordbox->lacking[0].sourceId == "3");
    assert(rekordbox->extra.size() == 1 && rekordbox->extra[0].sourceId == "2");
    const PlaylistDifference &warmup = differences[1];
    assert(warmup.name == "Warmup" && warmup.missingSomewhere());
    assert(!warmup.side("rekordbox")->hasPlaylist && warmup.side("engine")->hasPlaylist);
    std::cout << "case 1 (differences in tracks every library lists, and a playlist missing) OK\n";

    // Matching rekordbox: Engine gains b and loses c, OneLibrary nothing;
    // d stays (rekordbox does not list it).
    const auto toRekordbox = alignTo(peak, "rekordbox", catalogs, key);
    assert(toRekordbox.size() == 1 && toRekordbox[0].format == "engine");
    assert(toRekordbox[0].add.size() == 1 && toRekordbox[0].add[0].sourceId == "22");
    assert(toRekordbox[0].remove.size() == 1 && toRekordbox[0].remove[0].sourceId == "23");
    // Matching Engine: rekordbox and OneLibrary each gain c and lose b.
    const auto toEngine = alignTo(peak, "engine", catalogs, key);
    assert(toEngine.size() == 2);
    for (const auto &alignment : toEngine) {
        assert(alignment.add.size() == 1 && alignment.add[0].title == "c.mp3");
        assert(alignment.remove.size() == 1 && alignment.remove[0].title == "b.mp3");
    }
    std::cout << "case 2 (aligning to one library adds and removes in the others, rows of their own) OK\n";

    // A copy Clean Up replaced: rekordbox's "Set" holds the kept copy
    // (keep.mp3), Engine's still the removed one (old.mp3), which
    // rekordbox no longer lists. Matching rekordbox swaps them in Engine
    // instead of adding the kept copy beside the old one. A member
    // rekordbox does not list that is another song stays.
    {
        auto titled = [](Track t, std::string title, std::string artist) {
            t.title = std::move(title);
            t.artist = std::move(artist);
            return t;
        };
        const std::vector<PlaylistCatalog> copies = {
            {"rekordbox", {titled(row("rekordbox", "1", "keep.mp3", {"Set"}), "Song", "Artist")}},
            {"engine", {titled(row("engine", "21", "keep.mp3", {}), "Song", "Artist"),
                        titled(row("engine", "22", "old.mp3", {"Set"}), " song ", "ARTIST"),
                        titled(row("engine", "23", "mine.mp3", {"Set"}), "Other", "Artist")}},
        };
        const auto diff = findPlaylistDifferences(copies, key);
        assert(diff.size() == 1);
        const auto toRekordbox = alignTo(diff[0], "rekordbox", copies, key);
        assert(toRekordbox.size() == 1);
        assert(toRekordbox[0].add.size() == 1 && toRekordbox[0].add[0].sourceId == "21");
        assert(toRekordbox[0].remove.size() == 1 && toRekordbox[0].remove[0].sourceId == "22"
               && "the old copy goes out, the other song stays");
        assert(toRekordbox[0].replacements == 1);
        std::cout << "case 2b (a replaced copy is swapped, not doubled) OK\n";
    }

    // A playlist only Engine has, "Solo" with a.mp3 and d.mp3; rekordbox
    // and OneLibrary list a.mp3 and not d.mp3. Following Engine creates it
    // in both, each holding its own row for a.mp3 and nothing for d.mp3.
    // Following a library that lacks it offers nothing: it has nothing to
    // follow (Sebastian 2026-10-17).
    {
        const std::vector<PlaylistCatalog> solo = {
            {"rekordbox", {row("rekordbox", "1", "a.mp3", {})}},
            {"onelibrary", {row("onelibrary", "11", "a.mp3", {})}},
            {"engine", {row("engine", "21", "a.mp3", {"Solo"}), row("engine", "24", "d.mp3", {"Solo"})}},
        };
        const auto diff = findPlaylistDifferences(solo, key);
        assert(diff.size() == 1 && diff[0].name == "Solo" && diff[0].missingSomewhere());
        assert(diff[0].side("engine")->notInEveryLibrary == 1 && "d.mp3, counted");
        const auto toEngine = alignTo(diff[0], "engine", solo, key);
        assert(toEngine.size() == 2);
        assert(toEngine[0].format == "rekordbox" && toEngine[1].format == "onelibrary");
        for (const auto &alignment : toEngine) {
            assert(alignment.create && "the lacking library gets the playlist made");
            assert(alignment.add.size() == 1 && "only what that library lists");
            assert(alignment.add[0].sourceId == (alignment.format == "rekordbox" ? "1" : "11") && "its own row");
            assert(alignment.remove.empty() && alignment.replacements == 0);
        }
        assert(alignTo(diff[0], "rekordbox", solo, key).empty() && "a reference without the playlist offers nothing");
        assert(alignTo(diff[0], "onelibrary", solo, key).empty());
        // Peak exists everywhere: nothing there is created.
        for (const auto &alignment : alignTo(peak, "engine", catalogs, key)) {
            assert(!alignment.create);
        }
        // Warmup (Engine only, a.mp3): rekordbox and OneLibrary get it made.
        const auto warm = alignTo(warmup, "engine", catalogs, key);
        assert(warm.size() == 2 && warm[0].create && warm[1].create);
        std::cout << "case 2c (a library lacking the playlist gets it made with what it lists) OK\n";
    }

    // The reference's order (#334): "Set" lists z, m, a (positions 0, 1, 2);
    // by file key that is a, m, z. A library without it gets it made in the
    // reference's order, and one holding only m gets z and a added in the
    // reference's relative order (z before a), not a before z.
    {
        auto at = [](Track t, int position) {
            t.playlists[0].position = position;
            return t;
        };
        const std::vector<PlaylistCatalog> ordered = {
            {"rekordbox", {at(row("rekordbox", "1", "z.mp3", {"Set"}), 0), at(row("rekordbox", "2", "m.mp3", {"Set"}), 1),
                           at(row("rekordbox", "3", "a.mp3", {"Set"}), 2)}},
            {"onelibrary", {row("onelibrary", "11", "a.mp3", {}), row("onelibrary", "12", "m.mp3", {}),
                            row("onelibrary", "13", "z.mp3", {})}},
            {"engine", {row("engine", "21", "a.mp3", {}), row("engine", "22", "m.mp3", {"Set"}),
                        row("engine", "23", "z.mp3", {})}},
        };
        const auto diff = findPlaylistDifferences(ordered, key);
        assert(diff.size() == 1);
        const auto toRekordbox = alignTo(diff[0], "rekordbox", ordered, key);
        assert(toRekordbox.size() == 2);
        for (const auto &alignment : toRekordbox) {
            if (alignment.format == "onelibrary") {
                assert(alignment.create && alignment.add.size() == 3);
                assert(alignment.add[0].sourceId == "13" && alignment.add[1].sourceId == "12"
                       && alignment.add[2].sourceId == "11" && "z, m, a: the reference's order");
            } else {
                assert(alignment.format == "engine" && !alignment.create && alignment.add.size() == 2);
                assert(alignment.add[0].sourceId == "23" && alignment.add[1].sourceId == "21" && "z before a");
            }
        }
        std::cout << "case 2d (additions come in the reference playlist's order) OK\n";
    }

    // A file listed twice in the reference keeps its lowest position, whatever
    // order its rows arrive in: "Set" lists a at 5 and then at 0, z at 3. The
    // first row seen would put z before a; the lowest position puts a first.
    {
        auto at = [](Track t, int first, int second) {
            t.playlists[0].position = first;
            t.playlists.push_back({"Set", second});
            return t;
        };
        const std::vector<PlaylistCatalog> twice = {
            {"rekordbox", {at(row("rekordbox", "1", "z.mp3", {"Set"}), 3, 3), at(row("rekordbox", "3", "a.mp3", {"Set"}), 5, 0)}},
            {"engine", {row("engine", "21", "a.mp3", {}), row("engine", "23", "z.mp3", {})}},
        };
        const auto diff = findPlaylistDifferences(twice, key);
        assert(diff.size() == 1);
        const auto made = alignTo(diff[0], "rekordbox", twice, key);
        assert(made.size() == 1 && made[0].create && made[0].add.size() == 2);
        assert(made[0].add[0].sourceId == "21" && made[0].add[1].sourceId == "23" && "a (lowest position 0) before z (3)");
        std::cout << "case 2e (a file listed twice keeps its lowest position) OK\n";
    }

    // Agreeing libraries, and one library alone: nothing.
    const std::vector<PlaylistCatalog> agreeing = {
        {"rekordbox", {row("rekordbox", "1", "a.mp3", {"Peak"})}},
        {"engine", {row("engine", "21", "a.mp3", {"Peak"})}},
    };
    assert(findPlaylistDifferences(agreeing, key).empty());
    assert(findPlaylistDifferences({catalogs[0]}, key).empty());
    std::cout << "case 3 (agreeing libraries, or one library, report nothing) OK\n";

    // 4. Two Engine playlists spell one path (#324). The index merges them;
    //    narrowed to one id the plan is that playlist's alone.
    {
        const auto inEngineList = [](Track t, std::uint32_t id) {
            t.playlists.push_back({"Tw/Pl", -1, id});
            return t;
        };
        const std::vector<PlaylistCatalog> twinned = {
            {"rekordbox", {row("rekordbox", "1", "a.mp3", {"Tw/Pl"}), row("rekordbox", "2", "b.mp3", {"Tw/Pl"}),
                           row("rekordbox", "3", "c.mp3", {"Tw/Pl"})}},
            {"engine", {inEngineList(row("engine", "21", "a.mp3", {}), 5), inEngineList(row("engine", "22", "b.mp3", {}), 7),
                        row("engine", "23", "c.mp3", {})}},
        };
        const auto diff = findPlaylistDifferences(twinned, key);
        assert(diff.size() == 1);
        const auto engineAlignment = [](const std::vector<PlaylistAlignment> &all) {
            for (const auto &a : all) {
                if (a.format == "engine") {
                    return a;
                }
            }
            assert(false && "no engine alignment");
            return PlaylistAlignment{};
        };
        const auto five = alignFromOneEnginePlaylist(twinned, diff[0], "rekordbox", 5, key);
        assert(five);
        const auto toFive = engineAlignment(*five);
        assert(!toFive.create && toFive.add.size() == 2 && toFive.add[0].sourceId == "22" && toFive.add[1].sourceId == "23"
               && "playlist 5 holds a: b and c are added to it, b is not counted as held");
        const auto seven = alignFromOneEnginePlaylist(twinned, diff[0], "rekordbox", 7, key);
        assert(seven);
        const auto toSeven = engineAlignment(*seven);
        assert(toSeven.add.size() == 2 && toSeven.add[0].sourceId == "21" && toSeven.add[1].sourceId == "23");
        assert(twinned[1].tracks[0].playlists.size() == 1 && "the caller's catalogs are left as they were");
        // Not narrowable: no id, or an Engine member the reader gave no id.
        assert(!alignFromOneEnginePlaylist(twinned, diff[0], "rekordbox", 0, key));
        auto unkeyed = twinned;
        unkeyed[1].tracks[1].playlists[0].playlistId = 0;
        assert(!alignFromOneEnginePlaylist(unkeyed, diff[0], "rekordbox", 5, key));
        // The chosen id holds nothing: it would be created, so the plan
        // stays the union's (and the twins refuse at the scan).
        assert(!alignFromOneEnginePlaylist(twinned, diff[0], "rekordbox", 9, key));
        assert(!alignFromOneEnginePlaylist(twinned, diff[0], "engine", 5, key) && "an Engine reference is not narrowed");
        std::cout << "case 4 (one of two Engine playlists spelling a path is planned alone) OK\n";
    }
    // A file that cannot be told from another has no key (#475).
    {
        const auto unsureKey = [](const std::string &path) {
            return path.find("either") == std::string::npos ? path : std::string();
        };
        const std::vector<PlaylistCatalog> unsure = {
            {"rekordbox", {row("rekordbox", "1", "a.mp3", {"Peak", "Same"}), row("rekordbox", "2", "either.mp3", {"Peak", "Same", "Only"})}},
            {"engine", {row("engine", "21", "a.mp3", {"Same"}), row("engine", "22", "either3.mp3", {}),
                        row("engine", "23", "either.mp3", {"Peak", "Same"}), row("engine", "24", "either2.mp3", {"Peak"})}},
        };
        const auto found = findPlaylistDifferences(unsure, unsureKey);
        assert(found.size() == 2 && found[0].name == "Only" && found[1].name == "Peak"
               && "\"Same\" names the same files in both");
        const PlaylistDifference &only = found[0];
        assert(only.unsureTracks == 1 && only.side("rekordbox")->members == 1 && only.side("rekordbox")->hasPlaylist);
        assert(alignTo(only, "rekordbox", unsure, unsureKey).empty() && "no playlist is made for a track it cannot tell");
        const PlaylistDifference &both = found[1];
        assert((both.unsurePaths == std::vector<std::string>{"/stick/Contents/either.mp3", "/stick/Contents/either2.mp3"})
               && "and says which");
        assert(both.unsureTracks == 2 && both.side("engine")->members == 2 && both.side("engine")->hasPlaylist);
        const auto followed = alignTo(both, "rekordbox", unsure, unsureKey);
        assert(followed.size() == 1 && !followed[0].create && "Engine has the playlist, if only with what cannot be told");
        assert(followed[0].add.size() == 1 && followed[0].add[0].sourceId == "21" && followed[0].remove.empty());
        assert(alignTo(both, "engine", unsure, unsureKey).size() == 1 && "a.mp3 leaves rekordbox's, and nothing else");
        std::cout << "case 5 (a file that cannot be told from another is never moved) OK\n";
    }
    std::cout << "playlist_sync_test: all cases passed\n";
    return 0;
}
