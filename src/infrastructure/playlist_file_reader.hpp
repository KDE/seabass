// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "domain/playlist_file.hpp"

// Reading a playlist file off disk (#461): the file itself, and nothing
// else. The entries it names are only ever looked at by name (is there a
// regular file, how big, where does a link lead), never opened, and a
// network path (\\server\share, //server/share) is not even asked about,
// because on Windows asking can hang, or hand the person's login to that
// server. The XML of an XSPF file is read with no entity expansion and no
// DTD: a file that has one is refused.
namespace seabass::infrastructure
{

// An XSPF file's bytes: <title>, then per <track> the first <location>
// (percent-decoded when it is not a URL with a scheme) with its <title>
// and <duration>. Refuses, with a sentence a person can read, a file that
// is not XML, not an XSPF playlist, has a DTD or an entity, has more than
// domain::MaxPlaylistEntries tracks or a text longer than
// domain::MaxPlaylistLineBytes, or is larger than domain::MaxPlaylistFileBytes.
domain::ParsedPlaylist parseXspf(std::string_view bytes);

// Reads `utf8Path` (a regular file, never a pipe or a device) and parses it
// by its extension. `afterRead` is a seam called once the bytes are in, before
// the file is looked at again; a file that grew, shrank, changed or
// disappeared meanwhile is refused, not half read.
domain::ParsedPlaylist readPlaylistFile(const std::string &utf8Path, const std::function<void()> &afterRead = {});

// The facts resolvePlaylist() asks for, answered from the disk by name only.
// `asked` (may be empty) is called with the path before every question that
// reaches the disk, for a test to count them. exists() is true for a regular
// file only and false, without asking, for a network path.
domain::ResolveFacts diskResolveFacts(std::vector<std::string> candidates, std::vector<std::string> roots,
                                      std::function<std::string(const std::string &)> pathKey,
                                      std::function<void(const std::string &)> asked = {});

}  // namespace seabass::infrastructure
