// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"

namespace seabass::gui
{

struct StickCatalogRead
{
    application::CatalogTracks catalogs;

    // Catalogs whose database is present on the stick but could not be
    // read. Never silently folded into "absent": absent means "this
    // stick has no such catalog, so it protects no files", while a
    // failed read means "this stick HAS one and we do not know what it
    // protects". A caller about to delete files must refuse on a
    // non-empty list rather than proceed with partial knowledge.
    std::vector<std::string> failed;
    // For those of `failed` whose database could not even be looked at:
    // "<path>: <why>".
    std::vector<std::string> unlookable;
    // Why the songs in Engine's playlists did not read, empty when they did
    // (LibraryCatalogCache::StagedTracks::enginePlaylistsUnread, #643). Its
    // tracks are whole, so it is not among `failed`: who takes "in no
    // playlist" for a fact asks this one. The next call reads them again.
    std::string enginePlaylistsUnread;
};

// The formats whose database is on the stick, or may be: rekordbox, engine,
// onelibrary. Looks only, reads nothing.
std::vector<std::string> stickLibrariesPresent(const std::string &libraryPath);

// The folder of a library whose database is not in it, as a path on the
// stick, or empty. Such a library is not read and not among those present,
// yet it may need files that nothing else names: nothing is deleted then.
// Folders with no file in them are what a library removed on purpose left,
// and do not count.
std::string libraryFolderWithoutDatabase(const std::string &libraryPath);

// Reads every catalog present on the stick that `libraryPath` belongs
// to -- rekordbox, Engine and OneLibrary alike -- regardless of which
// one the caller happens to be working in.
//
// `libraryPath` is a catalog directory (".../PIONEER", ".../Engine
// Library"); the stick root is its parent. Reads go through
// LibraryCatalogCache, so a catalog already scanned this session costs
// nothing.
//
// This exists because "is this file still needed?" is a question about
// the stick, never about one catalog.
//
// Note that the three are not three separate libraries: OneLibrary
// (exportLibrary.db, "Device Library Plus") is the same rekordbox
// library as export.pdb in a newer format, so their track lists overlap
// heavily rather than adding up. That makes the single-catalog check
// worse, not better -- the two rekordbox formats do not agree on
// contents. Measured on RV2, where 1468 files on disk are referenced by
// something:
//
//   consulting only rekordbox   protects 1161 -> 307 referenced files
//                                                would look deletable
//   consulting only OneLibrary  protects 1451 ->  17
//   consulting only Engine      protects 1468 ->   0
//
// Those 307 are files the DJ can still play, that a cleanup run from the
// rekordbox side would have permanently destroyed. Engine happens to be
// a superset on this one stick; nothing guarantees that on the next.
StickCatalogRead readAllStickCatalogs(const std::string &libraryPath, application::ProgressReporter &progress,
                                        const application::CancellationToken &cancel);

// As readAllStickCatalogs(), at the first stage of each catalog
// (LibraryCatalogCache::Detail::Tracks: the rows and their playlists, no
// cues, no lengths probed), so a catalog Browse has loaded is not read
// again. Quiet: no progress.
StickCatalogRead readAllStickCatalogTracks(const std::string &libraryPath, const application::CancellationToken &cancel);

// What readAllStickCatalogs(libraryPath) would announce now, in the
// units its reads tick (LibraryCatalogCache::plannedUnits() per catalog
// present), for a caller announcing one bar before the first read
// (#58). Nothing when a catalog cannot be counted. Throws
// application::OperationCancelled when `cancel` is set before a count.
std::optional<size_t> plannedUnitsForAllStickCatalogs(
    const std::string &libraryPath,
    const application::CancellationToken &cancel = application::CancellationToken::none());

// When this stick's catalogs were last written, in seconds since the
// epoch, newest wins; 0 when none of them can be read.
//
// The one date a stick can offer about the DJ's own work. Cues, ratings
// and comments live in the catalog databases, so editing any of them
// rewrites the file this reads -- which makes its mtime a real answer to
// "has this stick been worked on since?", the question the last step of
// domain::metadata_merge's rule asks. Per stick rather than per track,
// because nothing finer exists to read.
//
// Newest of the catalogs present, not oldest: a DJ who cues in Engine
// leaves export.pdb untouched for months, and taking the older date
// would date their work to the last time some other program wrote.
//
// stick_backup::libraryChangedAt() does the work, the write-ahead logs
// included. 0, not known, once a player without a clock wrote one of them.
std::int64_t catalogsLastModified(const std::string &libraryPath);

// The catalog directory for one format on the stick that `libraryPath`
// belongs to: ".../PIONEER" for rekordbox and OneLibrary (two formats of
// one library), Engine's library directory for Engine.
//
// A page hands a controller a single path, whichever catalog the stick
// list happened to open, while a folded track carries rows of every
// catalog that lists it, and each row has to be read or written at the
// path for ITS OWN format. Handing an Engine reader the PIONEER folder
// points it at a database that is not there. Same derivation
// readAllStickCatalogs() uses to find the catalogs in the first place.
//
// Forward slashes on every platform (pathToGenericUtf8), not the native
// form: every caller turns the answer into a QString, and a QString path
// is forward-slash everywhere (gui/qt_path.hpp). It reaches a
// RestoreMetadataChange, a waveform read and the keys they are looked up
// by, and "E:\\Music\\PIONEER" beside the page's "E:/Music/PIONEER" is
// two spellings of one catalog.
std::string catalogPathForFormat(const std::string &libraryPath, const std::string &format);


}  // namespace seabass::gui
