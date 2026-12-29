// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "application/ports/progress_reporter.hpp"

namespace seabass::infrastructure::engine
{

struct EngineAnonymizationResult
{
    int tracksAnonymized = 0;
    int playlistsRenamed = 0;
    // Files in Database2 that no anonymizer scrubs, dropped rather than
    // shipped. hm.db -- the play history, with real titles, artists and
    // paths -- was going out in every export until this existed.
    std::vector<std::string> removedUnanonymizableFiles;
    // The ones it meant to drop and could not, each with why -- same
    // contract as tracksRefused below: a nonempty list means the export
    // must not be shared, because hm.db and its kind are exactly what is
    // in here. std::filesystem::remove() answers "did I unlink
    // something", not "is it gone" (see fs_remove.hpp), so this list is
    // the difference between the two.
    std::vector<std::string> unremovedUnanonymizableFiles;
    // PerformanceData rows whose waveform blob was emptied, when
    // slimForTesting was asked for. The cues in the same row are kept.
    int waveformRowsEmptied = 0;
    // Tracks libdjinterop refused to read or write (undecodable
    // performance data, which real libraries genuinely contain). Their
    // metadata is NOT anonymized, so a nonzero count here means the export
    // must not be shared -- the caller is expected to say so loudly.
    // Rows whose stale Track.filename column was rewritten from the
    // anonymized path (libdjinterop has no setter for it).
    int filenameColumnRows = 0;
    // AlbumArt rows whose image, kept in the database by older libraries,
    // was dropped. Artwork/ files are never copied into an export, so the
    // covers kept in the database go too.
    int albumArtImagesRemoved = 0;
    // AlbumArt rows whose hash was a path to a cover
    // ("image://fileart//<path>") and was rewritten so it names neither
    // the stick's label nor anything of the computer it came from.
    int artworkLinksScrubbed = 0;
    // Streaming tracks whose link ("streaming://TIDAL/Track/<id>") lost
    // the service's id for the recording, plus the OfflineStreamingMetadata
    // rows (schema 3.0.3) removed with their licence tokens.
    int streamingLinksScrubbed = 0;
    int tracksRefused = 0;
    std::string firstRefusalReason;
    std::string errorMessage;  // empty on success
};

// Produces an obfuscated copy of a real Engine Library at
// destinationRoot (created fresh -- refuses if it already exists):
// copies sourceRoot's Database2/ only (not Artwork/, dropped entirely),
// opens the *copy* via djinterop::engine::load_database(), and mutates
// it in place -- title/artist/comment/relative_path on every
// track (djinterop::track's own live setters, backed directly by the
// row -- no byte-length constraint the way rekordbox's DeviceSQL format
// has, since this is SQLite), every hot cue's/loop's label (the
// Engine-side equivalent of a rekordbox cue comment -- real free text a
// DJ typed per cue point, not just position/color), and every
// playlist/folder's name (whole tree, via root_playlists()/children()).
//
// Deliberately mutates the real database in place rather than
// rebuilding one via EngineLibraryCreator: that class doesn't carry
// over playlists yet, and the goal here is testing against a library as
// close to what real Engine DJ software actually produces as possible,
// not one this app generated.
//
// Two steps of the export, apart for their tests. Clears the cover images
// an older library keeps in AlbumArt.albumArt of the Engine library at
// `engineLibraryPath`, with the pages they sat on overwritten: the number
// of rows cleared, or -1 when that could not be done.
int stripAlbumArtImages(const std::string &engineLibraryPath);
// Rebuilds the database file so no overwritten value is left in it.
// False when that could not be done.
bool compactDatabase(const std::string &dbPath);

// "table.column" of every column of the Engine library at
// `engineLibraryPath` that holds a text an export may not (#598), and
// "OverviewData" when a folder there still has the id of a real library.
// Throws when the database cannot be read.
std::vector<std::string> engineColumnsWithOtherTexts(const std::string &engineLibraryPath);

// sourceRoot/destinationRoot are both "engineLibraryPath" paths -- the
// directory directly containing Database2/, matching
// LibdjinteropEngineReader's own convention.
EngineAnonymizationResult anonymizeEngineLibrary(
    const std::string &sourceRoot, const std::string &destinationRoot,
    // See AnonymizationOptions::slimForTesting: empties the waveform
    // blob and drops the .rgb previews, keeping the cues beside them.
    bool slimForTesting = false,
    // See AnonymizationOptions::keepWaveforms: the waveform blob and the
    // .rgb previews stay even when slimForTesting is given.
    bool keepWaveforms = false,
    application::ProgressReporter &reporter = application::NullProgressReporter::instance());

}  // namespace seabass::infrastructure::engine
