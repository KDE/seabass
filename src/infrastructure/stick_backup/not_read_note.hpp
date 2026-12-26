// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace seabass::infrastructure::stick_backup
{

class Zip64Reader;
struct BackupManifest;

// What a backup that could not read the whole stick did not get: the files
// that were on the stick and are not in the backup as the stick had them,
// and the folders it could not look into (#484). Written into
// SEABASS-SALVAGE.txt, below the text for people, so that a restore can tell
// a log the backup missed from one that came later.
//
// Not in the manifest: Seabass 1.0 refuses a manifest with a field it does
// not know, and an entry it does not know, but it skips the salvage log
// wherever it reads a backup. Its own updates leave none behind, so a note
// always belongs to the run that wrote it, and says so by its time.
//
//   seabass-not-read<TAB>1<TAB>createdAtUnix
//   file<TAB>path
//   place<TAB>folder         (the whole stick when empty)
//   end
//
// Paths escape tab, newline and backslash as the manifest does.
struct NotReadNote
{
    std::int64_t createdAtUnix = 0;  // the manifest's, of the run that wrote it
    std::vector<std::string> files;   // stick-relative
    std::vector<std::string> places;  // stick-relative folders, no trailing '/'

    // `path` is one of the files, or in one of the places.
    bool names(std::string_view path) const;
};

std::string serializeNotReadNote(const NotReadNote &note);

// The note in a salvage log's text; nullopt when there is none, or any line
// of it does not parse.
std::optional<NotReadNote> parseNotReadNote(std::string_view salvageLogText);

// The note of the backup `reader` holds, whose manifest is `manifest`, when
// it is that run's: the salvage log's entry and the note carry the
// manifest's time. Only a backup that ran to its end without reading
// everything (PartialSkipped) lists all it lacks; for any other nullopt.
std::optional<NotReadNote> notReadNoteOf(const Zip64Reader &reader, const BackupManifest &manifest);

}  // namespace seabass::infrastructure::stick_backup
