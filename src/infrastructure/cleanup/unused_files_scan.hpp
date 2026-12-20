// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"

namespace seabass::infrastructure::cleanup
{

// The files on a Pioneer stick that no library on it uses (#385): analysis
// files in PIONEER/USBANLZ, images in PIONEER/Artwork, and the temporary
// files an interrupted save left. rekordbox and Engine leave many small
// files, and on FAT32 every backup copies them one by one.
//
// This only lists. What deletes is a separate step, and it asks again.
//
// A file is "used" when ANY source on the stick names it, and when in doubt
// it is kept:
//  - export.pdb and exportExt.pdb, read as bytes: every
//    "/PIONEER/USBANLZ/..." and "/PIONEER/Artwork/..." in them, spelled in
//    ASCII or UTF-16, whichever table or row holds it;
//  - exportLibrary.db (OneLibrary), through its rows (analysisDataFilePath
//    and image.path);
//  - Engine's m.db, through every text value that names a place under
//    /PIONEER/ (a rekordbox import stores its covers there).
// A track's analysis is three files, .DAT, .EXT and .2EX, that differ only
// in extension, and a row names the .DAT: each is used when the stem is.
// An artwork image comes in sizes, a7.jpg and a7_m.jpg and any other
// "a7_<suffix>", and a row names the first: all are used when any is named.
enum class UnusedFileKind
{
    Analysis,
    Artwork,
    // "<file>.tmp-seabass-write": what a save that never finished left.
    WriteTemp,
};

struct UnusedFile
{
    // From the stick root, with "/": "PIONEER/USBANLZ/P039/000237A3/ANLZ0000.EXT".
    std::string relativePath;
    std::uint64_t bytes = 0;
    UnusedFileKind kind = UnusedFileKind::Analysis;
};

struct UnusedFilesScan
{
    std::vector<UnusedFile> files;
    std::uint64_t bytes = 0;
    // Which sources said what was used ("export.pdb", "exportExt.pdb",
    // "exportLibrary.db").
    std::vector<std::string> consulted;
    // Said next to the list: part of what could have been listed was left
    // out because the stick cannot say it is unused (no artwork named by
    // any row, an unreadable folder).
    std::vector<std::string> notes;
    // A folder could not be read in full: there may be more than listed.
    bool walkIncomplete = false;
    // False means offer nothing and show `refusal`.
    bool usable = false;
    std::string refusal;
};

// `failedCatalogs` names the libraries present on the stick that could not
// be read (gui::StickCatalogRead::failed): any makes the scan refuse, as
// scanStrayFiles does. A temporary file modified within `tempGraceSeconds` is
// not offered: an extra, for a look made while nothing holds the stick's
// save lock (the Clean Up notice). A caller that holds the lock has nothing of
// ours mid-save and passes 0, as a save that waits for one commit at the end
// leaves its temporaries for longer than any grace.
UnusedFilesScan scanUnusedFiles(const std::string &stickRoot, const std::vector<std::string> &failedCatalogs,
                                const application::CancellationToken &cancel, std::int64_t tempGraceSeconds = 600);

// The stems the bytes of a file name (lower case, no extension, "/"
// first), for the sources read as bytes. Public for tests.
std::vector<std::string> referencedStemsInBytes(const std::string &bytes);
// The stem of one path as a library spells it.
std::string referenceStem(const std::string &path);

}  // namespace seabass::infrastructure::cleanup
