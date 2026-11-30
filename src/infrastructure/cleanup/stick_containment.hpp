// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

namespace seabass::infrastructure::cleanup
{

// True when `filePath` lies under `stickRoot` (normalised, so spelling,
// case and separators do not matter, and the root itself does not
// count). The one rule every deletion on a stick is checked against,
// whoever built the list: a manifest records absolute paths, and a
// mount point can move underneath it.
//
// It compares spelling only. A path that reads as under the root can
// still lead off the stick through a link on the way; see
// foldersOnTheWay() for that.
bool isUnderStickRoot(const std::string &filePath, const std::string &stickRoot);

// Whether the folders between `stickRoot` and `filePath` are the
// stick's own: every folder below the root, down to the one holding the
// file, a real folder and not a link (infrastructure::folderKind()).
//
// The check isUnderStickRoot() cannot make. A library whose Contents
// folder (or any folder deeper down) is a link to a folder on the
// computer names its files as if they were on the stick, and deleting
// one through that spelling deletes the user's own file in the folder
// the link points at (#179).
//
// The root itself is not looked at: it is the place the user chose,
// and on Windows a stick mounted into a folder is a reparse point of
// its own. The file's path must reach it, though: its leading names,
// spelled as the file spells them, must be the root's own folder, not
// merely a spelling that folds to the same key (on a case-sensitive
// filesystem "STICK" is another folder than "Stick"). Every name after
// the root's, but the file's own, is then checked: they are counted,
// never found by comparing keys.
//
// Anything but SticksOwn means nothing is deleted, and each answer says
// why:
//   ThroughLink        a folder on the way is a link (or a junction, a
//                      mount point, a cloud placeholder on Windows)
//   NotTheStick        the path is not under the root, or its leading
//                      names lead to another folder than the root
//   NameWindowsAlters  on Windows a folder name ends in a dot or a space
//                      or holds a colon: the system drops the first two
//                      for a path without the \\?\ prefix, so the folder
//                      checked and the folder reached could differ, and a
//                      colon names a stream
//   CannotTell         ".", ".." or an empty name in the path, a folder
//                      that is missing or a file, or the system could
//                      not answer
//
// What this does not catch: a bind mount or another volume mounted on
// a folder under the stick is a real folder, not a link (comparing the
// device each folder is on would catch it). And between this check and
// the removal, only a second program replacing a folder by a link could
// slip through; Seabass assumes nothing else writes the stick while it
// works on it.
enum class FoldersOnTheWay
{
    SticksOwn,
    ThroughLink,
    NotTheStick,
    NameWindowsAlters,
    CannotTell,
};
FoldersOnTheWay foldersOnTheWay(const std::string &filePath, const std::string &stickRoot);

// Why a path is not the stick's own, as one plain clause about "it" (the
// file or folder the caller names), for a caller to finish: "...; nothing
// deleted", "X is not moved back, because ...". Empty for SticksOwn.
std::string whyNotTheSticksOwn(FoldersOnTheWay way);

}  // namespace seabass::infrastructure::cleanup
