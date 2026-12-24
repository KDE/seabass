// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::matchTracksAcrossSticks (#347): a track on one stick paired
// with the other stick's by place, by name and size, by tags and length
// with the audio asked when the lengths leave it open, and the shapes it
// must refuse to guess at.

#include <cassert>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "domain/audio_content_probe.hpp"
#include "domain/matching_policy.hpp"
#include "domain/stick_track_matching.hpp"

using namespace seabass::domain;
using Kind = StickTrackMatch::Kind;

namespace
{

const std::string A = "/tmp/stick-a";
const std::string B = "/tmp/stick-b";

Track track(const std::string &root, const std::string &place, std::uint64_t bytes, std::string title = {},
            std::string artist = {}, double duration = 0.0)
{
    Track t;
    t.format = "rekordbox";
    t.filePath = root + place;
    t.sourceId = place;
    t.fileSizeBytes = bytes;
    t.title = std::move(title);
    t.artist = std::move(artist);
    t.durationSeconds = duration;
    return t;
}

const auto key = [](const std::string &path) { return seabass::application::normalizedPathKey(path); };

// Content lengths by file, nullopt for a file it has no opinion on.
class FakeProbe : public AudioContentProbe
{
public:
    std::map<std::string, double> content;
    int asked = 0;
    std::optional<AudioContentSpan> measure(const std::string &file) override
    {
        ++asked;
        const auto it = content.find(file);
        if (it == content.end()) {
            return std::nullopt;
        }
        AudioContentSpan span;
        span.totalSeconds = it->second;
        return span;
    }
};

std::vector<StickTrackMatch> match(const std::vector<Track> &a, const std::vector<Track> &b,
                                   AudioContentProbe *probe = nullptr)
{
    return matchTracksAcrossSticks(a, A, b, B, key, probe);
}

}  // namespace

int main()
{
    MatchingPolicy::reset();

    // The place key: under the root, the leading '/' kept; elsewhere
    // nothing, a root that is only a prefix of another folder included.
    assert(stickPlaceKey(A + "/Contents/X/y.mp3", A, key) == "/contents/x/y.mp3");
    assert(stickPlaceKey(A + "/Contents/X/y.mp3", A + "/", key) == "/contents/x/y.mp3");
    assert(stickPlaceKey("/tmp/stick-ab/Contents/y.mp3", A, key).empty());
    assert(stickPlaceKey(A, A, key).empty());

    // 1. The same place on both sticks, spelled in another case: the same
    //    track, and the probe is not asked.
    {
        FakeProbe probe;
        const auto m = match({track(A, "/Contents/One/a.mp3", 1000, "t", "x", 200)},
                             {track(B, "/Contents/one/A.MP3", 1000, "t", "x", 200)}, &probe);
        assert(m.size() == 1);
        assert(m[0].kind == Kind::Same);
        assert(m[0].same() && m[0].same()->target == 0);
        assert(probe.asked == 0);
    }

    // 2. The same place, another size: another encoding there. Unsure,
    //    with that one file to choose.
    {
        const auto m = match({track(A, "/Contents/a.mp3", 1000)}, {track(B, "/Contents/a.mp3", 2000)});
        assert(m[0].kind == Kind::Unsure);
        assert(m[0].same() == nullptr);
        assert(m[0].candidates.size() == 1 && !m[0].candidates[0].strong);
    }

    // 3. The same place, the same size, lengths far apart: Unsure.
    {
        const auto m = match({track(A, "/Contents/a.mp3", 1000, "", "", 200)},
                             {track(B, "/Contents/a.mp3", 1000, "", "", 260)});
        assert(m[0].kind == Kind::Unsure);
    }

    // 4. A moved file: another folder, the same name and size. The same
    //    track.
    {
        const auto m = match({track(A, "/Contents/Old/a.flac", 4242)},
                             {track(B, "/Contents/x.flac", 1), track(B, "/Contents/New/a.flac", 4242)});
        assert(m[0].kind == Kind::Same);
        assert(m[0].same()->target == 1);
    }

    // 5. Moved, but the size differs, or is not known: a weak candidate,
    //    Unsure.
    {
        const auto m = match({track(A, "/Contents/Old/a.flac", 4242)}, {track(B, "/Contents/New/a.flac", 4000)});
        assert(m[0].kind == Kind::Unsure);
        const auto n = match({track(A, "/Contents/Old/a.flac", 0)}, {track(B, "/Contents/New/a.flac", 4000)});
        assert(n[0].kind == Kind::Unsure);
    }

    // 6. Two candidates: the same name and size in two folders. Unsure,
    //    both offered, never one picked.
    {
        const auto m = match({track(A, "/Contents/Old/a.flac", 4242)},
                             {track(B, "/Contents/One/a.flac", 4242), track(B, "/Contents/Two/a.flac", 4242)});
        assert(m[0].kind == Kind::Unsure);
        assert(m[0].candidates.size() == 2);
        assert(m[0].same() == nullptr);
    }

    // 7. None: nothing of that name, nor those tags.
    {
        const auto m = match({track(A, "/Contents/a.flac", 4242, "t", "x", 300)},
                             {track(B, "/Contents/b.flac", 4242, "u", "y", 300)});
        assert(m[0].kind == Kind::Missing);
        assert(m[0].candidates.empty());
        // And an empty stick.
        assert(match({track(A, "/Contents/a.flac", 1)}, {})[0].kind == Kind::Missing);
    }

    // 8. Another name, the same tags and length: weak, Unsure.
    {
        const auto m = match({track(A, "/Contents/a.flac", 10, "t", "x", 300)},
                             {track(B, "/Contents/renamed.flac", 20, "T", "X", 301)});
        assert(m[0].kind == Kind::Unsure);
        assert(m[0].candidates.size() == 1);
    }

    // 9. Another name, lengths in the window the audio settles. The probe
    //    says the music is the same length: a weak candidate. It says
    //    otherwise: none. It has no opinion: still a weak candidate (the
    //    safe side is a person's look, not a second copy).
    {
        const Track a = track(A, "/Contents/a.flac", 10, "t", "x", 300);
        const Track b = track(B, "/Contents/renamed.flac", 20, "t", "x", 306);
        FakeProbe agree;
        agree.content = {{a.filePath, 290.0}, {b.filePath, 291.0}};
        assert(match({a}, {b}, &agree)[0].kind == Kind::Unsure);
        assert(agree.asked == 2);
        FakeProbe disagree;
        disagree.content = {{a.filePath, 290.0}, {b.filePath, 296.0}};
        assert(match({a}, {b}, &disagree)[0].kind == Kind::Missing);
        FakeProbe silent;
        assert(match({a}, {b}, &silent)[0].kind == Kind::Unsure);
        assert(match({a}, {b}, nullptr)[0].kind == Kind::Unsure);
        // Beyond the window: not asked, not a candidate.
        FakeProbe farOne;
        const Track c = track(B, "/Contents/renamed.flac", 20, "t", "x", 330);
        assert(match({a}, {c}, &farOne)[0].kind == Kind::Missing);
        assert(farOne.asked == 0);
    }

    // 10. One file on the other stick that two of this stick's tracks
    //     could be: the one at its place keeps it; the other is Unsure.
    {
        const auto m = match({track(A, "/Contents/a.flac", 4242), track(A, "/Contents/Copy/a.flac", 4242)},
                             {track(B, "/Contents/a.flac", 4242)});
        assert(m[0].kind == Kind::Same);
        assert(m[1].kind == Kind::Unsure);
        assert(m[1].candidates.size() == 1 && m[1].candidates[0].target == 0);
    }

    // 11. Two of this stick's tracks, both moved, claiming one file: both
    //     Unsure.
    {
        const auto m = match({track(A, "/Contents/X/a.flac", 4242), track(A, "/Contents/Y/a.flac", 4242)},
                             {track(B, "/Contents/Z/a.flac", 4242)});
        assert(m[0].kind == Kind::Unsure);
        assert(m[1].kind == Kind::Unsure);
    }

    // 12. A streaming track: Unsure, nothing to choose. And a row for the
    //     other stick's streaming track is never a candidate.
    {
        Track streamed = track(A, "/Contents/a.flac", 4242);
        streamed.streamingSource = "TIDAL";
        const auto m = match({streamed}, {track(B, "/Contents/a.flac", 4242)});
        assert(m[0].kind == Kind::Unsure);
        assert(m[0].candidates.empty());
        Track other = track(B, "/Contents/a.flac", 4242);
        other.streamingSource = "TIDAL";
        assert(match({track(A, "/Contents/a.flac", 4242)}, {other})[0].kind == Kind::Missing);
    }

    // 13. Two rows of one file on the other stick (uncollapsed): still
    //     one track, the first.
    {
        Track engineRow = track(B, "/Contents/a.flac", 4242);
        engineRow.format = "engine";
        const auto m = match({track(A, "/Contents/Old/a.flac", 4242)}, {track(B, "/Contents/a.flac", 4242), engineRow});
        assert(m[0].kind == Kind::Same);
        assert(m[0].same()->target == 0);
    }

    // 14. The catalog's size stands in for a measured one.
    {
        Track a = track(A, "/Contents/Old/a.flac", 0);
        a.catalogFileBytes = 4242;
        assert(match({a}, {track(B, "/Contents/a.flac", 4242)})[0].kind == Kind::Same);
    }

    // 15. Order: one match per source track, in the source's order.
    {
        const auto m = match({track(A, "/Contents/b.flac", 1), track(A, "/Contents/a.flac", 2)},
                             {track(B, "/Contents/a.flac", 2)});
        assert(m.size() == 2 && m[0].source == 0 && m[1].source == 1);
        assert(m[0].kind == Kind::Missing && m[1].kind == Kind::Same);
    }

    // 16.-20. Places whose names differ only in letter case (#435): a
    //     case-sensitive stick holds both. The page's tools, by the
    //     strings alone: alike is the place spelled the same, pick the
    //     one spelled alike, else none.
    {
        int alikeAsked = 0;
        int pickAsked = 0;
        const auto placeOf = [](const Track &t, const std::string &root) { return t.filePath.substr(root.size()); };
        std::vector<Track> b;
        PlaceSpellings tools;
        tools.alike = [&](const Track &onA, const Track &onB) {
            ++alikeAsked;
            return placeOf(onA, A) == placeOf(onB, B);
        };
        tools.pick = [&](const Track &onA, const std::vector<std::size_t> &atPlace) -> std::optional<std::size_t> {
            ++pickAsked;
            for (const std::size_t t : atPlace) {
                if (placeOf(onA, A) == placeOf(b[t], B)) {
                    return t;
                }
            }
            return std::nullopt;
        };
        const auto spelled = [&](const std::vector<Track> &a, const PlaceSpellings &with) {
            return matchTracksAcrossSticks(a, A, b, B, key, nullptr, with);
        };
        const auto saysItCannotTell = [](const StickTrackMatch &m) {
            return m.kind == Kind::CannotTell && m.candidates.empty() && m.same() == nullptr
                   && m.reason.find("differ only in capitals or accents") != std::string::npos
                   && m.reason.find("left out") != std::string::npos && m.reason.find("--") == std::string::npos
                   && m.reason.find("\u2014") == std::string::npos;
        };

        // 16. Two files at the place, the same size: the one spelled like
        //     it, whichever comes first; the other is still found by name.
        b = {track(B, "/Contents/X/intro.mp3", 1000, "t", "x", 200), track(B, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)};
        auto m = spelled({track(A, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)}, tools);
        assert(m[0].kind == Kind::Same && m[0].same()->target == 1 && pickAsked == 1);
        std::swap(b[0], b[1]);
        m = spelled({track(A, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)}, tools);
        assert(m[0].kind == Kind::Same && m[0].same()->target == 0);
        m = spelled({track(A, "/Contents/Old/intro.mp3", 1000)}, tools);
        assert(m[0].kind == Kind::Unsure && m[0].candidates.size() == 2);
        std::cout << "16 (two files at one place: the one spelled alike) OK\n";

        // 17. Neither spelled like it: left out, both named, nothing asked.
        m = spelled({track(A, "/Contents/X/INTRO.mp3", 1000, "t", "x", 200)}, tools);
        assert(saysItCannotTell(m[0]));
        assert(m[0].reason.find("/Contents/X/Intro.mp3") != std::string::npos
               && m[0].reason.find("/Contents/X/intro.mp3") != std::string::npos);
        // 18. Without the tools such a place is never decided.
        assert(saysItCannotTell(spelled({track(A, "/Contents/X/Intro.mp3", 1000)}, {})[0]));
        std::cout << "17-18 (two files at one place, neither told: left out) OK\n";

        // 19. One file at every place: neither tool is asked.
        alikeAsked = pickAsked = 0;
        b = {track(B, "/Contents/one/A.MP3", 1000, "t", "x", 200), track(B, "/Contents/b.flac", 2),
             track(B, "/Contents/New/c.flac", 4242)};
        m = spelled({track(A, "/Contents/One/a.mp3", 1000, "t", "x", 200), track(A, "/Contents/b.flac", 2),
                     track(A, "/Contents/Old/c.flac", 4242)},
                    tools);
        assert(m[0].kind == Kind::Same && m[1].kind == Kind::Same && m[2].kind == Kind::Same);
        assert(alikeAsked == 0 && pickAsked == 0);
        std::cout << "19 (one file per place: the stick is not asked) OK\n";

        // 20. Two tracks of this stick at the place of one file of the
        //     other, the same size: the one spelled like it takes it,
        //     whichever comes first; the other is left out. Neither
        //     spelled like it, or no tools: both are.
        b = {track(B, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)};
        const Track upper = track(A, "/Contents/X/Intro.mp3", 1000, "t", "x", 200);
        const Track lower = track(A, "/Contents/X/intro.mp3", 1000, "t", "x", 200);
        for (const bool upperFirst : {true, false}) {
            m = spelled(upperFirst ? std::vector<Track>{upper, lower} : std::vector<Track>{lower, upper}, tools);
            const StickTrackMatch &ofUpper = m[upperFirst ? 0 : 1];
            const StickTrackMatch &ofLower = m[upperFirst ? 1 : 0];
            assert(ofUpper.kind == Kind::Same && ofUpper.same()->target == 0);
            // Its own file is not on the other stick: nothing there to
            // add by hand (N1 of the #435 review).
            assert(saysItCannotTell(ofLower) && ofLower.reason.find("another of them") != std::string::npos
                   && ofLower.reason.find("copied there first") != std::string::npos
                   && ofLower.reason.find("by hand") == std::string::npos);
        }
        m = spelled({upper, lower}, {});
        assert(saysItCannotTell(m[0]) && saysItCannotTell(m[1]));
        b = {track(B, "/Contents/X/INTRO.mp3", 1000, "t", "x", 200)};
        m = spelled({upper, lower}, tools);
        assert(saysItCannotTell(m[0]) && saysItCannotTell(m[1]));
        assert(m[0].reason.find("can't tell which one") != std::string::npos && m[0].reason.find("by hand") != std::string::npos);
        std::cout << "20 (two of this stick's tracks at one file's place: the one spelled alike) OK\n";

        // 21. Only one of this stick's two files matched (one of them in
        //     the playlist), one file at the place on the other: taken
        //     only when spelled like it, whichever of the two is matched.
        b = {track(B, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)};
        const std::vector<Track> onA{upper, lower};
        PlaceSpellings withSiblings = tools;
        withSiblings.siblings = [&](const Track &of) {
            std::vector<const Track *> others;
            for (const Track &t : onA) {
                if (t.filePath != of.filePath && key(t.filePath) == key(of.filePath)) {
                    others.push_back(&t);
                }
            }
            return others;
        };
        m = spelled({lower}, withSiblings);
        assert(saysItCannotTell(m[0]) && m[0].reason.find("another of them") != std::string::npos
               && m[0].reason.find("by hand") == std::string::npos);
        assert(m[0].reason.find("/Contents/X/Intro.mp3") != std::string::npos
               && m[0].reason.find("/Contents/X/intro.mp3") != std::string::npos);
        m = spelled({upper}, withSiblings);
        assert(m[0].kind == Kind::Same && m[0].same()->target == 0);
        // Spelled like neither: can't tell, and what to do.
        b = {track(B, "/Contents/X/INTRO.mp3", 1000, "t", "x", 200)};
        for (const Track &alone : onA) {
            m = spelled({alone}, withSiblings);
            assert(saysItCannotTell(m[0]) && m[0].reason.find("can't tell which one") != std::string::npos
                   && m[0].reason.find("by hand") != std::string::npos);
        }
        // Without `alike` nothing is taken where there are siblings.
        b = {track(B, "/Contents/X/Intro.mp3", 1000, "t", "x", 200)};
        PlaceSpellings siblingsAlone;
        siblingsAlone.siblings = withSiblings.siblings;
        assert(saysItCannotTell(spelled({upper}, siblingsAlone)[0]));
        // A sibling that could be the same file (spellingUnsure): whose
        // the file is is not claimed.
        {
            std::vector<Track> unsureA{upper, lower};
            unsureA[0].spellingUnsure = true;
            PlaceSpellings unsureSiblings = tools;
            unsureSiblings.siblings = [&](const Track &) { return std::vector<const Track *>{&unsureA[0]}; };
            m = spelled({lower}, unsureSiblings);
            assert(saysItCannotTell(m[0]) && m[0].reason.find("can't tell which one") != std::string::npos
                   && m[0].reason.find("another of them") == std::string::npos);
        }
        // An ordinary track, no siblings: another spelling on the other
        // stick is still the same place, as before.
        b = {track(B, "/Contents/X/INTRO.mp3", 1000, "t", "x", 200)};
        PlaceSpellings noSiblings = tools;
        noSiblings.siblings = [](const Track &) { return std::vector<const Track *>{}; };
        m = spelled({lower}, noSiblings);
        assert(m[0].kind == Kind::Same && m[0].same()->target == 0);
        std::cout << "21 (one of this stick's two files matched: taken only when spelled alike) OK\n";

        // 22. The advice the caller gives ends a reason whose file the
        //     other stick may hold (a playlist there that may hold it).
        b = {track(B, "/Contents/X/INTRO.mp3", 1000, "t", "x", 200)};
        PlaceSpellings advised = withSiblings;
        advised.advice = " Look there.";
        m = spelled({upper}, advised);
        assert(saysItCannotTell(m[0]) && m[0].reason.find("Look there.") != std::string::npos
               && m[0].reason.find("by hand") == std::string::npos);
        b = {track(B, "/Contents/X/intro.mp3", 1000), track(B, "/Contents/X/Intro.mp3", 1000)};
        m = spelled({track(A, "/Contents/X/INTRO.mp3", 1000)}, advised);
        assert(saysItCannotTell(m[0]) && m[0].reason.find("Look there.") != std::string::npos
               && m[0].reason.find("by hand") == std::string::npos);
        std::cout << "22 (the caller's advice) OK\n";

        // 23. A third row at the place whose file is gone (#435 review,
        //     R2): two files are there, and only they are counted and
        //     named.
        b = {track(B, "/Contents/X/intro.mp3", 1000), track(B, "/Contents/X/Intro.mp3", 1000),
             track(B, "/Contents/X/INTRO.mp3", 1000)};
        PlaceSpellings withGone = tools;
        withGone.gone = [](const Track &t) { return t.filePath.ends_with("/INTRO.mp3"); };
        m = spelled({track(A, "/Contents/X/IntrO.mp3", 1000)}, withGone);
        assert(saysItCannotTell(m[0]));
        assert(m[0].reason.find("two files") != std::string::npos && m[0].reason.find("three") == std::string::npos);
        assert(m[0].reason.find("/Contents/X/Intro.mp3") != std::string::npos
               && m[0].reason.find("/Contents/X/intro.mp3") != std::string::npos
               && m[0].reason.find("/Contents/X/INTRO.mp3") == std::string::npos);
        // All three there: all three counted and named, as before.
        m = spelled({track(A, "/Contents/X/IntrO.mp3", 1000)}, tools);
        assert(saysItCannotTell(m[0]) && m[0].reason.find("three files") != std::string::npos
               && m[0].reason.find("/Contents/X/INTRO.mp3") != std::string::npos);
        std::cout << "23 (a gone row at the place is not counted or named) OK\n";
    }

    std::cout << "stick_track_matching_test: all passed\n";
    return 0;
}
