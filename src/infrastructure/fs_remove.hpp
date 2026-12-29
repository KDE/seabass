// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <concepts>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

namespace seabass::infrastructure
{

struct NameListings;  // paths/twin_names.hpp

// Removes one file or one empty directory and answers whether it is
// gone. That is not the question std::filesystem::remove() answers.
//
// remove() answers "did I unlink something", and reports a name it
// cannot resolve as a quiet false with no error -- the same answer it
// gives for a file that was already deleted. On macOS that is not a
// theoretical difference. Its exFAT driver hands out decomposed names
// from a directory read ("Ko" + U+0308 for the "ö" in "Kölsch") and
// resolves either spelling for stat, but unlink and rmdir take only the
// one the name is stored in, composed or decomposed, and answer ENOENT
// for the other. An exact restore counted 42 folders as removed that
// were still on the stick, and said so in its summary; Clean Up would
// have told someone a track was deleted when it was not.
//
// So: remove, then look. If the entry is still there, retry the composed
// spelling of its name and the one its folder lists -- but only once the
// filesystem itself confirms the two names are one entry, so that where
// they are two files (ext4) nothing else is touched. There the first
// remove worked anyway.
//
// Paths are long-path prefixed here, so callers do not have to: a track
// under a long artist/album path can sit past Windows' MAX_PATH, where
// the unprefixed calls answer "not there" about a file that is present.
//
// A Mac can list two names that are one name to it, or one it cannot open
// (paths/twin_names.hpp). Such a name is refused, never counted as gone.
//
// `failure` is set only when the entry is still there afterwards, and
// carries a reason fit to show a person -- never the empty string, and
// never "The operation completed successfully".
bool removeEntry(const std::filesystem::path &target, std::string &failure);

// Never with text: on Windows a std::string becomes a path in the ANSI code
// page, a name with an accent is then another name, and "it is gone" is true
// of that one. pathFromUtf8() makes the path.
template <typename Target>
    requires(!std::same_as<Target, std::filesystem::path>)
bool removeEntry(const Target &target, std::string &failure) = delete;

// Why nothing may be removed, renamed or written over under this name, or
// nothing when it may. For a write that does not go through the two here, and
// for a name a library is to get. `listings` as in troubleWithNames().
std::error_code doubtAboutName(const std::filesystem::path &target, NameListings *listings = nullptr);

// The NameTrouble of a file a library names, or nothing: the Mac cannot tell it
// from another file, or cannot open it although it is there (#477). Never
// "missing", and nothing of it is to be removed, repaired or copied. Unread is
// for a file that reads as not there in a folder that could not be listed, as
// isItGone() has it; of one that is there such a folder says nothing.
std::error_code nameTroubleAt(const std::string &utf8Path, NameListings *listings = nullptr);
// The same, whether it is the second of the two.
bool cannotOpenByName(const std::error_code &trouble);

// Test seam, unset in the app: answers doubtAboutName() off a Mac, as a Mac
// would for a name its FAT32 or exFAT keeps as one with another.
inline std::function<std::error_code(const std::filesystem::path &)> doubtAboutNameForTesting;

// std::filesystem::rename() for a file Seabass did not name itself. macOS's
// FAT32 driver renames only by the spelling the name is stored in (#478), so
// a "no such file" for a file that is there is retried as removeEntry() does.
// Refuses, for either end, what removeEntry() refuses.
void renameEntry(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &ec);

}  // namespace seabass::infrastructure
