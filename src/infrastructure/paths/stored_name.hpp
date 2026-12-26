// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace seabass::infrastructure
{

// Test seam, unset in the app: whether two spellings of a name open one
// entry, as macOS answers it for a FAT32 or exFAT stick (#489). Set, every
// folder counts as listing names decomposed, as there.
extern std::function<bool(const std::filesystem::path &listed, const std::filesystem::path &composed)> sameEntryForTesting;

// Whether a name has a character past ASCII, the only ones that have two
// spellings.
bool hasAccent(std::string_view name);

// Whether the folders of the volume `root` is on list accented names
// decomposed whatever is stored: a Mac on FAT32 and exFAT (#489). APFS lists
// a name as it was written, and so does every other system.
bool listsNamesDecomposed(const std::filesystem::path &root);

// The name the stick stores for `listed`, the name its folder lists for
// `listedPath`. Other than `listed` only where `listedDecomposed`, and only
// when the composed spelling opens the entry the folder listed: a name
// another computer stored decomposed stays as it is.
std::string storedName(const std::filesystem::path &listedPath, const std::string &listed, bool listedDecomposed);

}  // namespace seabass::infrastructure
