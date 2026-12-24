// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

class AudioContentProbe;

// Which track on another stick one track is (#347, and the backup stick
// update of #348 after it). Pure: the filesystem is reached only through
// the probe, and the probe only for a pair the facts leave open.
//
// The answer is one of three, never a guess:
//   Same     exactly one track on the other stick is this one.
//   Missing  the other stick has nothing that could be it.
//   Unsure   several tracks could be it, or one could but the facts are
//            too weak to say so (another name; another size at the same
//            place; a length the audio could not settle). A person
//            decides; until then nothing is done with the track.
// And one the page does not ask about:
//   CannotTell  its place is shared by files whose names differ only in
//            letter case or accent form (#435), and which file it is
//            cannot be told: the track is left out, with the reason.
struct StickTrackMatch
{
    enum class Kind {
        Same,
        Missing,
        Unsure,
        CannotTell,
    };

    // A track on the other stick that may be this one, and why.
    struct Candidate
    {
        std::size_t target = 0;  // index into the other stick's tracks
        bool strong = false;     // the same place, or the same name and size
        std::string reason;
    };

    std::size_t source = 0;  // index into this stick's tracks
    Kind kind = Kind::Missing;
    // Same: the one track. Unsure: every track it could be, strong
    // first. Missing: none.
    std::vector<Candidate> candidates;
    // Why the answer is what it is, in a page's words.
    std::string reason;

    // The other stick's track for Same, else nullptr.
    const Candidate *same() const;
};

// For files whose places share a key but are spelled apart, in letter
// case or accent form (#435): a case-sensitive stick, or exFAT and NTFS
// for accents, can hold both. Asked only where a place key has more than
// one file; with neither given, such a place is never decided.
struct PlaceSpellings
{
    // Whether `source`'s place on its stick is spelled exactly as
    // `target`'s on the other.
    std::function<bool(const Track &source, const Track &target)> alike;
    // Which of the other stick's tracks sharing `source`'s place key
    // (indices into its tracks) `source` is: the one spelled alike, else
    // the one that stick says it is. nullopt when it cannot be told.
    std::function<std::optional<std::size_t>(const Track &source, const std::vector<std::size_t> &atPlace)> pick;
    // This stick's other files sharing `source`'s place key, whether in
    // the list matched or not: where there are any, one file of the other
    // stick at that place is taken only when spelled alike (`alike`).
    // Pointers into a list that outlives the call.
    std::function<std::vector<const Track *>(const Track &source)> siblings;
    // Whether the other stick's `target` names a file that is not there:
    // such a row is neither counted nor named among the files at a place
    // whose file cannot be told, while two others are (#435).
    std::function<bool(const Track &target)> gone;
    // Ends a CannotTell reason whose file the other stick may hold: what
    // a person can do about it. Not used where the track's own file is
    // not on the other stick.
    std::string advice = defaultAdvice();

    // "Add it to that playlist on the other stick by hand, ..."
    static std::string defaultAdvice();
};

// The tracks of one stick each paired with the other stick's. Both lists
// are one Track per file (application::collapseCatalogRows), their
// filePath absolute; the roots are the two sticks' mount points, which
// make the paths comparable as places on a stick. `pathKey` is
// application::normalizedPathKey.
//
// In order of strength:
//  1. The same place on both sticks (both were exported from one
//     library, the usual case). The same track unless the sizes or the
//     lengths the catalogs record disagree: then Unsure, since another
//     file at the same place is another encoding or another edit.
//  2. Elsewhere on the other stick, the same file name and the same
//     size: a strong candidate (a file moved by hand).
//  3. The same name with another or an unknown size, or another name
//     with the same title, artist and a length within
//     MatchingPolicy::exactMatchSeconds(): a weak candidate. A length
//     further apart, up to MatchingPolicy::compareAudioSeconds(), is
//     asked of the probe: the music between the silences the same length
//     keeps it a weak candidate, another length drops it. With no probe,
//     or no opinion from it, it stays a weak candidate: a track left
//     Unsure costs a person a look, one called Missing would be copied a
//     second time.
// Two files of the other stick at one place key: `spellings.pick` names
// the one, or the track is CannotTell. Two tracks of this stick at the
// place of one file of the other: the one spelled like it
// (`spellings.alike`) takes it, the others are CannotTell; with none or
// several spelled like it, every one of them is. The same where only one
// of those tracks is matched and `spellings.siblings` names the others.
// Places with one file on each side never ask either.
// Same needs exactly one candidate and a strong one. A track on the
// other stick that two of this stick's tracks could be is Unsure for
// every one of them it is not the same place for: which of two copies it
// stands for is not for this code to pick.
//
// A streaming track (Track::streamingSource) is no file on either stick
// and comes back Unsure, with nothing to choose from.
//
// One match per source track, in the order of `source`.
std::vector<StickTrackMatch> matchTracksAcrossSticks(const std::vector<Track> &source, const std::string &sourceRoot,
                                                     const std::vector<Track> &target, const std::string &targetRoot,
                                                     const std::function<std::string(const std::string &)> &pathKey,
                                                     AudioContentProbe *probe, const PlaceSpellings &spellings = {});

// A file's place on its stick ("/Contents/A/b.mp3"), by its key and the
// stick root's key, both from `pathKey`; empty when the file is not under
// the root. Lowercased and normalised as pathKey makes it: a key to
// compare, never a path to open.
std::string stickPlaceKey(const std::string &filePath, const std::string &stickRoot,
                          const std::function<std::string(const std::string &)> &pathKey);

}  // namespace seabass::domain
