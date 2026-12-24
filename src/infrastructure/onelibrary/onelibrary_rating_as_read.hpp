// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// OneLibrary's rating of a file as one read found it (#440), apart from
// onelibrary_cue_writer.hpp so a caller that includes sqlite3.h can hold
// one: sqlcipher_dyn.hpp declares SQLite's names of its own.

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace seabass::infrastructure::onelibrary
{

// One content row of a file and its rating: nullopt for NULL; `readable`
// false for a stored value that is not a whole number, which tells
// nothing.
struct OneLibraryRatingAsRead
{
    int64_t contentId = 0;
    std::optional<int64_t> rating;
    bool readable = true;

    bool operator==(const OneLibraryRatingAsRead &) const = default;
};
// Every row of one file, by content id, the way a write finds the file's
// rows (the exact spelling, else the one other spelling the stick's
// filesystem folds to it): empty when no row lists the file.
using OneLibraryRatingsAsRead = std::vector<OneLibraryRatingAsRead>;

// A stored rating as the readers give it: 0 stars is no rating, as NULL
// is, so the two are the same rating and neither is a change from the
// other.
inline std::optional<int64_t> oneLibraryStars(const std::optional<int64_t> &rating)
{
    return rating && *rating > 0 ? rating : std::nullopt;
}

// The rating every row of `rows` holds, as the readers give it, in
// `*stars` (nullopt for none). False when no row lists the file, a row's
// rating is unreadable, or the rows hold different ratings: then there is
// no one rating to name.
inline bool oneRatingOf(const OneLibraryRatingsAsRead &rows, std::optional<int64_t> *stars)
{
    if (rows.empty() || std::any_of(rows.begin(), rows.end(), [](const OneLibraryRatingAsRead &r) { return !r.readable; })) {
        return false;
    }
    const std::optional<int64_t> first = oneLibraryStars(rows.front().rating);
    if (std::any_of(rows.begin(), rows.end(),
                    [&](const OneLibraryRatingAsRead &r) { return oneLibraryStars(r.rating) != first; })) {
        return false;
    }
    *stars = first;
    return true;
}

// Why a file's rating in OneLibrary can never be read: none of these,
// a content table without a rating column, or the file's rows in two
// other spellings.
enum class OneLibraryRatingNever { No, NoRatingColumn, TwoSpellings };

// What oneLibraryRatingsOf() could not read, for good: a save leaves
// these ratings alone however often it is tried.
struct OneLibraryRatingsLeftOut
{
    // The content table has no rating column: no file has a rating there.
    bool noRatingColumn = false;
    // The files whose rows are in two other spellings, as passed in.
    std::set<std::string> twoSpellings;

    // Why `filePath`'s rating can never be read, as passed in.
    OneLibraryRatingNever of(const std::string &filePath) const
    {
        return noRatingColumn                  ? OneLibraryRatingNever::NoRatingColumn
            : twoSpellings.count(filePath) != 0 ? OneLibraryRatingNever::TwoSpellings
                                                : OneLibraryRatingNever::No;
    }
};

// The ratings of `filePaths` (absolute, on the stick) in the stick's
// exportLibrary.db, by file path, in one query over the content table,
// read from a copy as oneLibraryContentPaths() reads. A file whose rows
// are in two other spellings, which a write refuses, is left out: nothing
// says which rows are its. A content table without a rating column gives
// nothing. Either is said in `*leftOut`; without one, the missing column
// throws. Throws when the database cannot be read.
std::map<std::string, OneLibraryRatingsAsRead> oneLibraryRatingsOf(const std::string &pioneerRoot,
                                                                   const std::vector<std::string> &filePaths,
                                                                   OneLibraryRatingsLeftOut *leftOut = nullptr);

}  // namespace seabass::infrastructure::onelibrary
