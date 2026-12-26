// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace seabass::application
{

// The key of each track of one stick, by its stick-relative path, for what
// pairs rekordbox, Engine and the record of the last export (#474).
//
// It is normalizedPathKey, except where the stick holds two files under one
// ("Café" with é as one character, and as e plus an accent): those get a key
// each, the path as it is spelled. The stick is asked only about a key that
// is spelled in more than one way, once; a library spelled alike everywhere
// costs no look at it. A file that is not there, or that only one spelling
// opens, stays one track, unless the record has it in both forms of an accent
// and not both open: it had two files then, and each keeps a key of its own.
//
// Where the stick cannot tell, the key stays the shared one and is listed in
// unsure(), or in recordUnsure() when only the record is spelled otherwise.
class StickTrackKeys
{
public:
    StickTrackKeys() = default;
    // `library`: the paths of the libraries' rows. `recorded`: those of the
    // record, which name files that may be gone from both.
    StickTrackKeys(const std::string &stickRoot, const std::vector<std::string> &library,
                   const std::vector<std::string> &recorded);

    // Empty for an empty path.
    std::string keyOf(const std::string &stickRelativePath) const;

    // Whether two paths share a normalizedPathKey and are two files.
    bool twoFiles(const std::string &a, const std::string &b) const;

    // Keys whose rows may be of more than one file: nothing can be planned
    // for them.
    const std::set<std::string> &unsure() const { return m_unsure; }
    // Whether `path` is under one of those and every spelling the libraries
    // have of it opens a file: two files, and none is missing.
    bool unsureAndAllThere(const std::string &path) const;
    // Keys whose recorded track may have been another file than the one the
    // libraries have: what the record says of it is no reason to remove it.
    const std::set<std::string> &recordUnsure() const { return m_recordUnsure; }
    // Keys told apart by the record alone, where the libraries have more than
    // one of them: two tracks, or one file that was recorded twice. Each with
    // the normalizedPathKey they share.
    const std::map<std::string, std::string> &recordedApart() const { return m_recordedApart; }

private:
    std::unordered_map<std::string, std::string> m_ownKeys;  // by path, where it is not normalizedPathKey
    std::set<std::string> m_unsure;
    std::set<std::string> m_allThere;  // of m_unsure
    std::set<std::string> m_recordUnsure;
    std::map<std::string, std::string> m_recordedApart;
};

// The keys, as `keys` gives them, under which a library lists two tracks of
// almost one name, one of them without its file (#488), as a save learns
// them (infrastructure::paths::learnTwoTracks(), #479): a row of another
// library under that key may be either one's. `libraries`: each library's
// stick-relative paths, one list a library. A name without an accent costs
// no look at the stick.
std::set<std::string> keysOfTwoTracks(const std::string &stickRoot, const std::vector<std::vector<std::string>> &libraries,
                                      const StickTrackKeys &keys);

// keyOf() as the function the planner and the record take; normalizedPathKey
// for none.
std::function<std::string(const std::string &)> trackKeyFunction(std::shared_ptr<const StickTrackKeys> keys);

}  // namespace seabass::application
