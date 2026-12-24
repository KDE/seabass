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
// Track::filePath carries it (empty when the row stores none). The row's
// tempo and key as Track carries them, where they were asked for and could
// be read. A header of its own, free of the export.pdb parser's.
struct TrackFiles
{
    std::string analysisFile;
    std::string filePath;
    std::optional<double> bpm = std::nullopt;
    std::optional<std::string> key = std::nullopt;
};

// The files of the track with this export.pdb id (pdb_lookup.cpp). Nullopt
// if no track with that id exists, or it has no analyze_path recorded.
// Throws when export.pdb cannot be read. `tempoAndKey` reads those too; one
// that cannot be read is left out, and costs none of the files.
std::optional<TrackFiles> findTrackFiles(const std::string &pioneerRoot, uint32_t trackId, bool tempoAndKey = false);

}  // namespace seabass::infrastructure::rekordbox
