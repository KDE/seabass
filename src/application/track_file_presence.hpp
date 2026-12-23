// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>

#include "domain/track.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

// Whether a catalog row's audio file is actually there to be played. A file
// that cannot be looked at is CannotTell, not NotThere: nothing offers to
// remove its rows as missing.
//
// A regular file, NOT anything that exists. A directory exists, and a directory at a
// track's path is a shape real sticks produce -- a half-finished copy, or
// a filesystem repair that turned a cross-linked chain into a directory
// entry. exists() called that healthy, so Library Health told the person
// the file was fine and the failure only appeared later, when something
// tried to read it. Found by the X3 rig check (tools/rig_file_failure.cpp),
// which plants exactly that and asks whether anyone is told.
//
// Lives here rather than inline at each call site because it was inline
// at each call site: LibraryConsistencyController and rig_read had
// separate copies of the same wrong rule, and a fix to one would have
// left the other disagreeing about what "missing" means.
//
// Streaming rows are not this function's business -- they have no local
// file by definition and every caller skips them first.
inline infrastructure::Presence trackFilePresence(const domain::Track &track, std::string *why = nullptr)
{
    using infrastructure::Presence;
    if (track.filePath.empty()) {
        // A path that could not be read is not a row without a file.
        if (track.pathUnread) {
            if (why != nullptr) {
                *why = "its path could not be read";
            }
            return Presence::CannotTell;
        }
        return Presence::NotThere;
    }
    const infrastructure::Looked looked = infrastructure::lookAt(pathFromUtf8(track.filePath));
    if (looked.cannotTell()) {
        if (why != nullptr) {
            *why = looked.error.message();
        }
        return Presence::CannotTell;
    }
    return looked.isFile() ? Presence::There : Presence::NotThere;
}

inline bool trackFileIsPresent(const domain::Track &track)
{
    return trackFilePresence(track) == infrastructure::Presence::There;
}

}  // namespace seabass::application
