// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

// Which columns of a library's database may hold a text in an anonymized
// export, and what it has to look like there (#598). The anonymizers take
// out every other text and the check before the zip refuses one, so a
// column that a newer Engine or rekordbox adds is one of those too, until
// somebody has looked at it and put it on the list in the .cpp.
//
// A text is any value stored as text or as a blob, whatever its column was
// declared as; numbers are not looked at.
namespace seabass::infrastructure
{

enum class LibraryDatabase { Engine, OneLibrary };

// Plain SQLite and SQLCipher do not fit into one translation unit, so the
// database is handed in as what can be done with it. Both throw on an error.
struct LibraryDatabaseAccess
{
    // Every row of `sql`, as text; a NULL as an empty one.
    std::function<std::vector<std::vector<std::string>>(const std::string &sql, int columns)> rows;
    std::function<void(const std::string &sql)> run;
};

// Takes out every text that may not stay: NULL where the column takes one,
// else an empty text, and in a table nothing is known of the whole row.
// Texts the anonymizers write themselves are left alone, so one they failed
// to replace is found below rather than hidden here. Throws when a text
// could not be taken out.
void clearOtherTexts(LibraryDatabase kind, const LibraryDatabaseAccess &database);

// A key's, a colour's or a history's name in export.pdb: `usual` when it says nothing about
// whose library this is, `replaced` when it is what the anonymizer writes
// there, cut to the length of the name it replaced.
bool isUsualKeyName(const std::string &name);
bool isUsualColourName(const std::string &name);
bool isUsualHistoryName(const std::string &name);
bool isReplacedKeyName(const std::string &name);
bool isReplacedColourName(const std::string &name);
bool isReplacedHistoryName(const std::string &name);
// The path of a picture there: "/PIONEER/Artwork/00001/a7.jpg", as rekordbox
// and Seabass name them (PdbRowWriter::artworkPathFor()).
inline constexpr const char *RemovedArtworkPath = "Artwork/removed.jpg";
bool isUsualArtworkPath(const std::string &path);
bool isReplacedArtworkPath(const std::string &path);
// The path of a track's analysis file there, and what stands in its place
// when it is of another form: no track has that one.
inline constexpr const char *RemovedAnalysisPath = "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT";
bool isUsualAnalysisPath(const std::string &path);
// The other texts of a track, which no person writes: nothing, a number, a
// date, ON or OFF.
bool isUsualTrackText(const std::string &text);
// "/Contents/" and a file name, as the anonymizer writes a track's path, cut
// or padded to the length of the old one. Of the file name, only that it is
// not in another folder.
bool isReplacedTrackFolder(const std::string &path);
// The same for any other name there: `word` and a number, cut.
bool isNumberedAndCut(const std::string &text, const std::string &word);

// "table.column" of every column with a text in it that may not stay.
std::vector<std::string> columnsWithOtherTexts(LibraryDatabase kind, const LibraryDatabaseAccess &database);

// The id of an Engine library in an export: the first is the library's own,
// the others are those its tracks came from.
std::string neutralLibraryId(std::size_t index);

// Whether `value` reads as the id of a library that is not one of those.
bool isRealLibraryId(const std::string &value);

// Puts the ids above in place of an Engine library's own and of those of the
// libraries its tracks and playlist entries came from. Two that were
// different stay different. Returns the ids replaced, the first one's
// replacement being neutralLibraryId(0) and so on.
std::vector<std::string> replaceLibraryIds(const LibraryDatabaseAccess &engineDatabase);

}  // namespace seabass::infrastructure
