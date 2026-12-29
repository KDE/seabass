// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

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
    std::string genre;  // #368
    static ValueOrigins all(const std::string &stick) { return {stick, stick, stick, stick, stick, stick}; }
    bool operator==(const ValueOrigins &) const = default;
};

// What a plan needs to tell its stick's own values from another's. It decides
// how a replaced value is shown, never which value wins.
struct KnownOrigins
{
    std::string stick;  // the plan's own; empty when it has no id to trust
    std::map<std::string, ValueOrigins> ofStored;  // by the stored Track::sourceId
    // The stored tracks this stick was the last to be backed up to: their
    // playlists are its own.
    std::set<std::string> lastFromThisStick = {};

    ValueOrigins of(const std::string &storedId) const
    {
        const auto found = ofStored.find(storedId);
        return found == ofStored.end() ? ValueOrigins{} : found->second;
    }
    bool isThisStick(const std::string &from) const { return !stick.empty() && from == stick; }
};

// Of a backup, each value for itself: another copy of the song on this stick
// has the backup's, so that this one differs was no question of which is
// newer. store() keeps it.
struct AmongCopies
{
    bool cues = false;
    bool engineCues = false;
    bool rating = false;
    bool comment = false;
    bool genre = false;
};

// The values of a track that go when others are written over them. One tick
// takes every value that wins, so each that goes over another is told apart
// from one that fills a blank. Only what the DJ would miss: not details or the
// stick's own playlists, which are meant to be refreshed, nor a play count that
// only went up.
struct ReplacedValues
{
    int cues = 0;        // that have no copy in what is written
    int engineCues = 0;  // the same of Engine's own
    int cueNames = 0;    // of cues that stay, Engine's own among them
    std::optional<int> rating;
    std::string comment;
    // Of a restore, where the libraries differ on it.
    std::vector<int> moreRatings;
    std::vector<std::string> moreComments;
    std::optional<int> playCount;  // a higher one than is written
    std::string genre;  // of a backup (#368); a restore never replaces one
    bool playlists = false;  // some, and another stick may have brought them
    // Cues, their names, a rating or a comment among them came from another
    // stick, or nothing tells from which: decided by hand, Select All leaves
    // the track. Never for a play count, which no one sets, or playlists.
    bool conflict = false;
    // Which of the two is newer is not known (#658). A conflict as well.
    bool orderUnknown = false;
    AmongCopies amongCopies;
    // Of a restore: a library on the stick could not be read, so what goes, or
    // is newer there, is not known (#661). A conflict as well, also where
    // nothing else of this goes.
    bool libraryUnread = false;
    // Each cue, name, rating and comment of these by itself, to compare what
    // goes with what was said would go. Filled for a backup.
    std::set<std::string> each;

    // Whether something goes, or may be another stick's, that `said` does not
    // have: whoever read `said` has not agreed to it.
    bool goesBeyond(const ReplacedValues &said) const
    {
        return (conflict && !said.conflict) || (orderUnknown && !said.orderUnknown)
            || !std::includes(said.each.begin(), said.each.end(), each.begin(), each.end());
    }
    bool any() const
    {
        return cues > 0 || engineCues > 0 || cueNames > 0 || rating || !comment.empty() || playCount || playlists
            || !genre.empty();
    }
};

}  // namespace seabass::domain
