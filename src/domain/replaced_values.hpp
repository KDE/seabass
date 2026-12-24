// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <map>
#include <optional>
#include <string>

namespace seabass::domain
{

// Which stick each value of a stored track was taken from (#460): the id of
// a stick that can be told apart from every other
// (application::StickIdentity::strongId()), empty where that is not known.
// The id is never shown and never logged. A stick cloned byte for byte has
// its original's id, and counts as the same stick.
struct ValueOrigins
{
    std::string cues;
    std::string engineCues;
    std::string rating;
    std::string comment;
    std::string playCount;
    static ValueOrigins all(const std::string &stick) { return {stick, stick, stick, stick, stick}; }
    bool operator==(const ValueOrigins &) const = default;
};

// What a plan needs to tell its stick's own values from another's. It decides
// how a replaced value is shown, never which value wins.
struct KnownOrigins
{
    std::string stick;  // the plan's own; empty when it has no id to trust
    std::map<std::string, ValueOrigins> ofStored;  // by the stored Track::sourceId

    ValueOrigins of(const std::string &storedId) const
    {
        const auto found = ofStored.find(storedId);
        return found == ofStored.end() ? ValueOrigins{} : found->second;
    }
    bool isThisStick(const std::string &from) const { return !stick.empty() && from == stick; }
};

// The values of a track that go when others are written over them. One tick
// takes every value that wins, so each that goes over another is told apart
// from one that fills a blank. Only what the DJ would miss: not playlists or
// details, which are meant to be refreshed, nor a play count that only went up.
struct ReplacedValues
{
    int cues = 0;        // that have no copy in what is written
    int engineCues = 0;  // the same of Engine's own
    std::optional<int> rating;
    std::string comment;
    std::optional<int> playCount;  // a higher one than is written
    // Cues, a rating or a comment among them came from another stick, or
    // nothing tells from which: decided by hand, Select All leaves the
    // track. Never for a play count, which no one sets.
    bool conflict = false;

    bool any() const { return cues > 0 || engineCues > 0 || rating || !comment.empty() || playCount; }
};

}  // namespace seabass::domain
