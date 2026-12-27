// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_pairing.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>

#include "domain/matching_policy.hpp"

namespace seabass::domain
{

namespace
{

using Places = std::vector<std::string>;
using Sizes = std::map<std::string, std::uint64_t>;

Places placesOf(const std::vector<Track> &tracks, const std::string &root,
                const std::function<std::string(const std::string &)> &pathKey)
{
    Places places;
    places.reserve(tracks.size());
    for (const Track &track : tracks) {
        places.push_back(stickPlaceKey(track.filePath, root, pathKey));
    }
    return places;
}

Sizes measuredSizes(const std::vector<Track> &tracks, const Places &places, const std::set<std::string> &inDoubt)
{
    Sizes sizes;
    std::set<std::string> twice;  // files whose names share a key: whose size it is, is not known
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (places[i].empty() || tracks[i].fileSizeBytes == 0 || inDoubt.contains(places[i])) {
            continue;
        }
        if (!sizes.emplace(places[i], tracks[i].fileSizeBytes).second) {
            twice.insert(places[i]);
        }
    }
    for (const std::string &place : twice) {
        sizes.erase(place);
    }
    return sizes;
}

std::uint64_t sizeAt(const Sizes &sizes, const std::string &place)
{
    const auto found = sizes.find(place);
    return found == sizes.end() ? 0 : found->second;
}

bool sameLength(const Track &a, const Track &b)
{
    return a.durationSeconds > 0.0 && b.durationSeconds > 0.0
        && std::fabs(a.durationSeconds - b.durationSeconds) <= MatchingPolicy::exactMatchSeconds();
}

}  // namespace

PairedSticks pairSticks(const std::vector<Track> &a, const std::string &rootA, const std::set<std::string> &inDoubtOnA,
                        const std::vector<Track> &b, const std::string &rootB, const std::set<std::string> &inDoubtOnB,
                        const std::function<std::string(const std::string &)> &pathKey, const SticksInCommon *note,
                        AudioContentProbe *probe, const PlaceSpellings &spellings)
{
    const Places placesA = placesOf(a, rootA, pathKey);
    const Places placesB = placesOf(b, rootB, pathKey);
    PairedSticks result;
    TrackPairing &pairing = result.pairing;
    pairing.inDoubtOnA = inDoubtOnA;
    pairing.inDoubtOnB = inDoubtOnB;
    pairing.sizesOnA = measuredSizes(a, placesA, inDoubtOnA);
    pairing.sizesOnB = measuredSizes(b, placesB, inDoubtOnB);

    const std::vector<StickTrackMatch> matches = matchTracksAcrossSticks(a, rootA, b, rootB, pathKey, probe, spellings);
    std::set<std::size_t> taken;  // B's tracks that are one of A's for certain
    for (const StickTrackMatch &match : matches) {
        if (const StickTrackMatch::Candidate *same = match.same()) {
            taken.insert(same->target);
        }
    }

    // The same file but for its tags, written on one of the sticks.
    const auto tagsWritten = [&](const StickTrackMatch &match) {
        if (note == nullptr || match.kind != StickTrackMatch::Kind::Unsure || match.candidates.size() != 1) {
            return false;
        }
        const std::size_t target = match.candidates.front().target;
        const std::string &placeOnA = placesA[match.source];
        const auto noted = note->tracks.find(placesB[target]);
        if (taken.contains(target) || noted == note->tracks.end() || noted->second.placeOnA != placeOnA || !sameLength(a[match.source], b[target])) {
            return false;
        }
        const std::uint64_t sizeOnA = sizeAt(pairing.sizesOnA, placeOnA);
        const std::uint64_t sizeOnB = sizeAt(pairing.sizesOnB, placesB[target]);
        return sizeOnA != 0 && sizeOnB != 0 && (sizeOnA == noted->second.sizeOnA || sizeOnB == noted->second.sizeOnB);
    };

    for (const StickTrackMatch &match : matches) {
        const std::string &placeOnA = placesA[match.source];
        if (match.kind == StickTrackMatch::Kind::Missing || placeOnA.empty()) {
            continue;
        }
        if (match.kind == StickTrackMatch::Kind::Same || tagsWritten(match)) {
            pairing.same.push_back({placeOnA, placesB[match.candidates.front().target]});
            continue;
        }
        pairing.leftOutOnA.insert(placeOnA);
        result.whyLeftOut[placeOnA] = match.reason;
        for (const StickTrackMatch::Candidate &candidate : match.candidates) {
            pairing.leftOutOnB.insert(placesB[candidate.target]);
        }
        if (match.kind == StickTrackMatch::Kind::CannotTell) {
            pairing.leftOutOnB.insert(placeOnA);  // the files at its own place there
        }
    }
    return result;
}

}  // namespace seabass::domain
