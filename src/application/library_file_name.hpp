// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <string_view>

namespace seabass::application
{

// The first 16 hex digits of the SHA-256 of `text`: far more than enough
// to keep a person's folders or sticks apart, short enough for a file name.
std::string shortSha256Hex(std::string_view text);

// True for an id StickIdentity::libraryId() built from label and capacity
// ("<label>-<bytes>"), the one a stick without a filesystem UUID gets.
// Tells it apart by shape from the ids that carry their own identity: a
// filesystem UUID, a FAT or exFAT serial ("ABCD-1234"), a Windows volume
// serial (8 hex digits), a folder id ("folder-" and 16 hex digits).
bool isLabelKeyedLibraryId(const std::string &id);

// The file name stem of the files kept per library: staged edits and
// edit-lock cookies. An id with an identity of its own keeps the name it
// has always had (StickIdentity::sanitizeForFileName). A label-keyed one
// becomes "label-" and 16 hex digits of its hash, so two labels that differ
// in any way, case included, never share a file, on any file system (#330).
std::string libraryFileStem(const std::string &id);

// The stem builds before #330 used for `id`, or empty when that is the
// stem libraryFileStem() gives anyway. Such a file may hold another
// stick's id (the old names flattened every other character to '_'), so a
// caller takes one only after checking the id stored inside.
std::string legacyLibraryFileStem(const std::string &id);

}  // namespace seabass::application
