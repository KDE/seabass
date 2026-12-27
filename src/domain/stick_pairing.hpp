// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "domain/stick_comparison.hpp"
#include "domain/stick_track_matching.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

struct PairedSticks
{
    TrackPairing pairing;
    // Why a track of A was left out, by its place, in a page's words.
    std::map<std::string, std::string> whyLeftOut;
};

// Pairs the tracks of the main stick A with its backup's (#348), one Track
// per file as matchTracksAcrossSticks() takes them, for compareSticks().
//
// That one leaves a file at the same place with another size undecided, and
// writing tags changes the size. The note settles it: with the two places as
// it has them, the other stick's file at the size it notes, and the length
// the same, it is that file with its tags written on one stick. Without a
// note, or with both sizes otherwise, it is left out.
//
// Only sizes measured on the stick (Track::fileSizeBytes) are used for this
// and handed on, never what a library says, and none of a place in doubt: a
// Mac may have measured the other of two files there.
PairedSticks pairSticks(const std::vector<Track> &a, const std::string &rootA, const std::set<std::string> &inDoubtOnA,
                        const std::vector<Track> &b, const std::string &rootB, const std::set<std::string> &inDoubtOnB,
                        const std::function<std::string(const std::string &)> &pathKey, const SticksInCommon *note,
                        AudioContentProbe *probe = nullptr, const PlaceSpellings &spellings = {});

}  // namespace seabass::domain
