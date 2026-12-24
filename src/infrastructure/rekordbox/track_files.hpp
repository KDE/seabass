// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace seabass::infrastructure::rekordbox
{

// The files one catalog row names: its analysis file as stored
// ("/PIONEER/USBANLZ/.../ANLZ0000.DAT") and its audio file, absolute, as
// Track::filePath carries it (empty when the row stores none). A header of
// its own, free of the export.pdb parser's.
struct TrackFiles
{
    std::string analysisFile;
    std::string filePath;
};

// The files of the track with this export.pdb id (pdb_lookup.cpp). Nullopt
// if no track with that id exists, or it has no analyze_path recorded.
// Throws when export.pdb cannot be read.
std::optional<TrackFiles> findTrackFiles(const std::string &pioneerRoot, uint32_t trackId);

}  // namespace seabass::infrastructure::rekordbox
