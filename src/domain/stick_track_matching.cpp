// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_track_matching.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

#include "domain/audio_content_probe.hpp"
#include "domain/matching_policy.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

std::string basenameOf(const std::string &path)
{
    const size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

std::string nameOf(const Track &track)
{
    return normalizeFilename(track.filename.empty() ? basenameOf(track.filePath) : track.filename);
}

// The size a track's file has: measured on the stick when it could be,
// else as its catalog recorded it.
std::uint64_t sizeOf(const Track &track)
{
    return track.fileSizeBytes > 0 ? track.fileSizeBytes : track.catalogFileBytes;
}

// Both known and apart: a size or length one side does not know is no
// evidence either way.
bool sizesDiffer(const Track &a, const Track &b)
{
    return sizeOf(a) > 0 && sizeOf(b) > 0 && sizeOf(a) != sizeOf(b);
}

bool lengthsDiffer(const Track &a, const Track &b)
{
    return a.durationSeconds > 0.0 && b.durationSeconds > 0.0
           && std::fabs(a.durationSeconds - b.durationSeconds) > MatchingPolicy::exactMatchSeconds();
}

// The probe's answer for two files, the way duplicate_cue_consolidation
// asks it: the music between the silences the same length. nullopt is
// "no opinion".
std::optional<bool> audioAgrees(const Track &a, const Track &b, AudioContentProbe *probe)
{
    if (probe == nullptr || a.filePath.empty() || b.filePath.empty()) {
        return std::nullopt;
    }
    const auto spanA = probe->measure(a.filePath);
    if (!spanA || spanA->contentSeconds() <= 0.0) {
        return std::nullopt;
    }
    const auto spanB = probe->measure(b.filePath);
    if (!spanB || spanB->contentSeconds() <= 0.0) {
        return std::nullopt;
    }
    return std::fabs(spanA->contentSeconds() - spanB->contentSeconds()) <= MatchingPolicy::exactMatchSeconds();
}

}  // namespace

const StickTrackMatch::Candidate *StickTrackMatch::same() const
{
    return kind == Kind::Same && candidates.size() == 1 ? &candidates.front() : nullptr;
}

std::string stickPlaceKey(const std::string &filePath, const std::string &stickRoot,
                          const std::function<std::string(const std::string &)> &pathKey)
{
    if (filePath.empty() || stickRoot.empty()) {
        return {};
    }
    const std::string file = pathKey(filePath);
    std::string root = pathKey(stickRoot);
    if (root.empty()) {
        return {};
    }
    if (root.back() != '/') {
        root += '/';
    }
    if (file.size() <= root.size() || file.compare(0, root.size(), root) != 0) {
        return {};
    }
    return file.substr(root.size() - 1);  // keeps the leading '/'
}

std::vector<StickTrackMatch> matchTracksAcrossSticks(const std::vector<Track> &source, const std::string &sourceRoot,
                                                     const std::vector<Track> &target, const std::string &targetRoot,
                                                     const std::function<std::string(const std::string &)> &pathKey,
                                                     AudioContentProbe *probe)
{
    // The other stick's tracks by the three things a track is found by.
    // One entry per place: two rows for one file that slipped through
    // uncollapsed are still one track.
    std::map<std::string, std::size_t> targetByPlace;
    std::map<std::string, std::vector<std::size_t>> targetByName;
    std::map<std::string, std::vector<std::size_t>> targetByTags;
    for (std::size_t i = 0; i < target.size(); ++i) {
        const Track &track = target[i];
        if (track.filePath.empty() || !track.streamingSource.empty()) {
            continue;
        }
        const std::string place = stickPlaceKey(track.filePath, targetRoot, pathKey);
        if (place.empty() || !targetByPlace.emplace(place, i).second) {
            continue;
        }
        targetByName[nameOf(track)].push_back(i);
        if (auto tags = titleArtistKey(track)) {
            targetByTags[*tags].push_back(i);
        }
    }

    std::vector<StickTrackMatch> matches;
    matches.reserve(source.size());
    // Per target track, the source tracks that have it as a candidate,
    // and whether one of them has it at the same place.
    std::map<std::size_t, std::vector<std::size_t>> claims;
    std::map<std::size_t, std::size_t> claimedAtPlace;

    for (std::size_t s = 0; s < source.size(); ++s) {
        const Track &track = source[s];
        StickTrackMatch match;
        match.source = s;
        if (!track.streamingSource.empty() || track.filePath.empty()) {
            match.kind = StickTrackMatch::Kind::Unsure;
            match.reason = track.streamingSource.empty() ? "the track's file is not known"
                                                         : "a streaming track, which is no file to copy";
            matches.push_back(std::move(match));
            continue;
        }
        const std::string place = stickPlaceKey(track.filePath, sourceRoot, pathKey);

        // 1. The same place.
        if (const auto at = targetByPlace.find(place); !place.empty() && at != targetByPlace.end()) {
            const Track &other = target[at->second];
            StickTrackMatch::Candidate candidate;
            candidate.target = at->second;
            if (sizesDiffer(track, other)) {
                candidate.reason = "the same place, but " + std::to_string(sizeOf(other)) + " bytes there where this "
                                   "stick has " + std::to_string(sizeOf(track));
            } else if (lengthsDiffer(track, other)) {
                candidate.reason = "the same place, but another length";
            } else {
                candidate.strong = true;
                candidate.reason = "the same place on both sticks";
            }
            claims[at->second].push_back(s);
            claimedAtPlace.emplace(at->second, s);
            match.candidates.push_back(std::move(candidate));
            matches.push_back(std::move(match));
            continue;
        }

        // 2 and 3. Elsewhere, by name and size, or by tags and length.
        std::map<std::size_t, StickTrackMatch::Candidate> found;
        if (const auto named = targetByName.find(nameOf(track)); named != targetByName.end()) {
            for (const std::size_t t : named->second) {
                StickTrackMatch::Candidate candidate;
                candidate.target = t;
                const Track &other = target[t];
                if (sizeOf(track) > 0 && sizeOf(track) == sizeOf(other) && !lengthsDiffer(track, other)) {
                    candidate.strong = true;
                    candidate.reason = "the same name and the same size, elsewhere on the stick";
                } else if (sizesDiffer(track, other)) {
                    candidate.reason = "the same name, but another size";
                } else {
                    candidate.reason = "the same name; the size cannot be compared";
                }
                found.emplace(t, std::move(candidate));
            }
        }
        if (const auto tags = titleArtistKey(track); tags && track.durationSeconds > 0.0) {
            if (const auto tagged = targetByTags.find(*tags); tagged != targetByTags.end()) {
                for (const std::size_t t : tagged->second) {
                    const Track &other = target[t];
                    if (found.contains(t) || other.durationSeconds <= 0.0) {
                        continue;
                    }
                    const double apart = std::fabs(other.durationSeconds - track.durationSeconds);
                    StickTrackMatch::Candidate candidate;
                    candidate.target = t;
                    if (apart <= MatchingPolicy::exactMatchSeconds()) {
                        candidate.reason = "another name, but the same title, artist and length";
                    } else if (apart <= MatchingPolicy::compareAudioSeconds()) {
                        const std::optional<bool> agrees = audioAgrees(track, other, probe);
                        if (agrees && !*agrees) {
                            continue;
                        }
                        candidate.reason = agrees ? "another name and length, but the same title, artist and music"
                                                  : "another name and length, the same title and artist; the "
                                                    "audio could not be compared";
                    } else {
                        continue;
                    }
                    found.emplace(t, std::move(candidate));
                }
            }
        }
        for (auto &[t, candidate] : found) {
            claims[t].push_back(s);
            match.candidates.push_back(std::move(candidate));
        }
        matches.push_back(std::move(match));
    }

    // The answers, once every claim is known.
    for (StickTrackMatch &match : matches) {
        if (!match.reason.empty()) {
            continue;  // decided above (no file)
        }
        for (StickTrackMatch::Candidate &candidate : match.candidates) {
            const auto atPlace = claimedAtPlace.find(candidate.target);
            const bool ownPlace = atPlace != claimedAtPlace.end() && atPlace->second == match.source;
            if (ownPlace) {
                continue;
            }
            if (claims[candidate.target].size() > 1) {
                candidate.strong = false;
                candidate.reason += atPlace != claimedAtPlace.end()
                                        ? "; it is another track's at the same place"
                                        : "; another track on this stick could be it too";
            }
        }
        std::stable_sort(match.candidates.begin(), match.candidates.end(),
                         [&](const auto &a, const auto &b) {
                             if (a.strong != b.strong) {
                                 return a.strong;
                             }
                             return target[a.target].filePath < target[b.target].filePath;
                         });
        if (match.candidates.empty()) {
            match.kind = StickTrackMatch::Kind::Missing;
            match.reason = "not on the other stick";
        } else if (match.candidates.size() == 1 && match.candidates.front().strong) {
            match.kind = StickTrackMatch::Kind::Same;
            match.reason = match.candidates.front().reason;
        } else {
            match.kind = StickTrackMatch::Kind::Unsure;
            match.reason = match.candidates.size() == 1
                               ? match.candidates.front().reason
                               : std::to_string(match.candidates.size()) + " tracks on the other stick could be it";
        }
    }
    return matches;
}

}  // namespace seabass::domain
