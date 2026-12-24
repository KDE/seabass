// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_track_matching.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <optional>
#include <utility>

#include "domain/audio_content_probe.hpp"
#include "domain/matching_policy.hpp"
#include "domain/product_names.hpp"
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

// A file's place as its stick spells it ("/Contents/A/b.mp3"), for a
// page; its name alone where it is not under the root as spelled.
std::string spelledPlace(const std::string &filePath, const std::string &root)
{
    const std::string base = !root.empty() && root.back() == '/' ? root.substr(0, root.size() - 1) : root;
    const auto separator = [](char c) { return c == '/' || c == '\\'; };  // path-ok: a file path
    if (!base.empty() && filePath.size() > base.size() && filePath.compare(0, base.size(), base) == 0
        && separator(filePath[base.size()])) {
        return filePath.substr(base.size());
    }
    return basenameOf(filePath);
}

// "A and B", "A, B and C".
std::string listed(const std::vector<std::string> &names)
{
    std::string text;
    for (std::size_t i = 0; i < names.size(); ++i) {
        text += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
    }
    return text;
}

std::string countOf(std::size_t files)
{
    return files == 2 ? "two" : files == 3 ? "three" : std::to_string(files);
}

// Why a track of this stick, one of `names` sharing a place key, does
// not take the other stick's one file there, `there`. `othersFile`: that
// file is known to be another of them, so this track's own file is not
// on the other stick at all and nothing there could be added by hand.
std::string mirrorReason(const std::vector<std::string> &names, const std::string &there, bool othersFile,
                         const std::string &advice)
{
    const std::string pair = "This stick has " + countOf(names.size())
                             + " files whose names differ only in capitals or accents (" + listed(names) + ")";
    if (othersFile) {
        return pair + ", and the other stick has only " + there
               + ", which is another of them. This track's own file would have to be copied there first, and Seabass "
                 "doesn't put a file beside one whose name differs only in capitals or accents, so the track was left "
                 "out.";
    }
    return pair + ", and the other stick has one of them, " + there
           + ", and Seabass can't tell which one it is, so the track was left out." + advice;
}

}  // namespace

std::string PlaceSpellings::defaultAdvice()
{
    return " Add it to that playlist on the other stick by hand, in " + std::string(product_names::kRekordbox) + " or "
           + std::string(product_names::kEngineDj) + ".";
}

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
                                                     AudioContentProbe *probe, const PlaceSpellings &spellings)
{
    // The other stick's tracks by the three things a track is found by.
    // A place key holds one file, or more where their names differ only
    // in letter case or accent form (#435).
    std::map<std::string, std::vector<std::size_t>> targetByPlace;
    std::map<std::string, std::vector<std::size_t>> targetByName;
    std::map<std::string, std::vector<std::size_t>> targetByTags;
    for (std::size_t i = 0; i < target.size(); ++i) {
        const Track &track = target[i];
        if (track.filePath.empty() || !track.streamingSource.empty()) {
            continue;
        }
        const std::string place = stickPlaceKey(track.filePath, targetRoot, pathKey);
        if (place.empty()) {
            continue;
        }
        // Two rows of one file that slipped through uncollapsed, spelled
        // alike, are still one track.
        std::vector<std::size_t> &atPlace = targetByPlace[place];
        if (std::any_of(atPlace.begin(), atPlace.end(),
                        [&](std::size_t other) { return target[other].filePath == track.filePath; })) {
            continue;
        }
        atPlace.push_back(i);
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
    // Every source track that has a target track at its own place: more
    // than one only where this stick spells one place key two ways.
    std::map<std::size_t, std::vector<std::size_t>> atPlaceClaims;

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
            std::optional<std::size_t> picked;
            if (at->second.size() == 1) {
                picked = at->second.front();
            } else if (spellings.pick) {
                picked = spellings.pick(track, at->second);
            }
            if (!picked) {
                std::vector<std::string> names;
                std::vector<std::string> there;
                for (const std::size_t t : at->second) {
                    names.push_back(spelledPlace(target[t].filePath, targetRoot));
                    if (!(spellings.gone && spellings.gone(target[t]))) {
                        there.push_back(names.back());
                    }
                }
                if (there.size() >= 2) {
                    names = std::move(there);
                }
                match.kind = StickTrackMatch::Kind::CannotTell;
                match.reason = "The other stick has " + countOf(names.size())
                               + " files whose names differ only in capitals or accents (" + listed(names)
                               + "), and Seabass can't tell which one this is, so the track was left out."
                               + spellings.advice;
                matches.push_back(std::move(match));
                continue;
            }
            // This stick has other files at that place key, not all of
            // them matched now: the other stick's one file there is this
            // track's only when spelled like it (#435).
            if (at->second.size() == 1 && spellings.siblings) {
                const std::vector<const Track *> others = spellings.siblings(track);
                const Track &only = target[*picked];
                if (!others.empty() && !(spellings.alike && spellings.alike(track, only))) {
                    // Whose it is, where every one of them is told apart
                    // from the others.
                    bool sure = !track.spellingUnsure && spellings.alike;
                    std::size_t owners = 0;
                    std::vector<std::string> names{spelledPlace(track.filePath, sourceRoot)};
                    for (const Track *other : others) {
                        sure = sure && !other->spellingUnsure;
                        owners += spellings.alike && spellings.alike(*other, only) ? 1 : 0;
                        names.push_back(spelledPlace(other->filePath, sourceRoot));
                    }
                    match.kind = StickTrackMatch::Kind::CannotTell;
                    match.reason = mirrorReason(names, spelledPlace(only.filePath, targetRoot), sure && owners == 1,
                                                spellings.advice);
                    matches.push_back(std::move(match));
                    continue;
                }
            }
            const Track &other = target[*picked];
            StickTrackMatch::Candidate candidate;
            candidate.target = *picked;
            if (sizesDiffer(track, other)) {
                candidate.reason = "the same place, but " + std::to_string(sizeOf(other)) + " bytes there where this "
                                   "stick has " + std::to_string(sizeOf(track));
            } else if (lengthsDiffer(track, other)) {
                candidate.reason = "the same place, but another length";
            } else {
                candidate.strong = true;
                candidate.reason = "the same place on both sticks";
            }
            claims[*picked].push_back(s);
            claimedAtPlace.emplace(*picked, s);
            atPlaceClaims[*picked].push_back(s);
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

    // One file of the other stick at the place of two of this stick's:
    // the one spelled like it takes it, the others are left out; with
    // none or several spelled like it, every one of them is.
    for (const auto &[t, claimants] : atPlaceClaims) {
        if (claimants.size() < 2) {
            continue;
        }
        std::vector<std::size_t> alike;
        if (spellings.alike) {
            std::copy_if(claimants.begin(), claimants.end(), std::back_inserter(alike),
                         [&](std::size_t s) { return spellings.alike(source[s], target[t]); });
        }
        const std::optional<std::size_t> winner = alike.size() == 1 ? std::optional<std::size_t>(alike.front()) : std::nullopt;
        std::vector<std::string> names;
        for (const std::size_t s : claimants) {
            names.push_back(spelledPlace(source[s].filePath, sourceRoot));
        }
        const std::string there = spelledPlace(target[t].filePath, targetRoot);
        for (const std::size_t s : claimants) {
            if (winner == s) {
                continue;
            }
            StickTrackMatch &match = matches[s];
            match.kind = StickTrackMatch::Kind::CannotTell;
            match.candidates.clear();
            match.reason = mirrorReason(names, there, winner.has_value(), spellings.advice);
        }
        if (winner) {
            claimedAtPlace[t] = *winner;
        } else {
            claimedAtPlace.erase(t);
        }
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
