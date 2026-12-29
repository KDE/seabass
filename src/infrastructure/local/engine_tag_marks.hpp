// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <stdexcept>

#include "domain/engine_tag_tree.hpp"

// Which playlists in Engine are rekordbox's My Tags (#369):
// <stick>/Seabass/engine-my-tags.tsv (paths::stickEngineMyTags). Beside
// engine-folders and not in it: an older Seabass refuses a save over a line
// it does not know there. One file for the stick and not one per library
// uuid: a player can give the library a new uuid, and the tree would be the
// DJ's own from then on, with a second one made beside it.
//
//   seabass-engine-my-tags <TAB> 1 <TAB> libraryUuid
//   r|c|t <TAB> id <TAB> parentListId <TAB> title <TAB> category <TAB> name
//
// with tab, newline, return and backslash as \t \n \r \\ in the text fields.
namespace seabass::infrastructure::local
{

// The file is there and could not be read, is not one of these, or is of a
// newer version. A save stops at it: taken for "no marks", the tree would be
// made a second time.
class EngineTagMarksError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// No marks when there is no file.
domain::EngineTagMarks readEngineTagMarks(const std::filesystem::path &stickRoot);

// Writes the file whole, or removes it when there is nothing to mark. False
// when it could not.
bool writeEngineTagMarks(const std::filesystem::path &stickRoot, const domain::EngineTagMarks &marks);

}  // namespace seabass::infrastructure::local
