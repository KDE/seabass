// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// OneLibrary's rating of a file as one read found it (#440), apart from
// onelibrary_cue_writer.hpp so a caller that includes sqlite3.h can hold
// one: sqlcipher_dyn.hpp declares SQLite's names of its own.

#include <cstdint>
#include <map>
#include <optional>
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

// The ratings of `filePaths` (absolute, on the stick) in the stick's
// exportLibrary.db, by file path, in one query over the content table,
// read from a copy as oneLibraryContentPaths() reads. A file whose rows
// are in two other spellings, which a write refuses, is left out: nothing
// says which rows are its. Throws when the database cannot be read.
std::map<std::string, OneLibraryRatingsAsRead> oneLibraryRatingsOf(const std::string &pioneerRoot,
                                                                   const std::vector<std::string> &filePaths);

}  // namespace seabass::infrastructure::onelibrary
