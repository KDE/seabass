// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "domain/my_tags.hpp"

namespace seabass::infrastructure::rekordbox
{

// The My Tags in PIONEER/rekordbox/exportExt.pdb (#369), by export.pdb's
// track ids. `isTrack` says whether export.pdb lists a track of that id.
// Reads, never writes, and never throws for what is wrong with the file:
//
//  - no such file: MyTags::State::NotCarried for every track;
//  - a file or a page of its two tag tables that does not read, a chain of
//    pages that does not end, or a damaged row of the table saying which
//    track has which tag (nothing tells whose it was): Unread for every
//    track;
//  - a damaged row of the table of tags: Unread for the tracks that have a
//    tag no row gives.
domain::MyTagCatalog readExportExtTags(const std::string &pioneerRoot,
                                       const std::function<bool(std::uint32_t)> &isTrack);

}  // namespace seabass::infrastructure::rekordbox
