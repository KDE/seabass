// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace seabass::gui
{

class SaveContext;

// The My Tags in PIONEER/rekordbox/exportExt.pdb when a row of export.pdb is
// taken out and another one takes its place (#625): players that read that
// file find a track's tags by the track's id in export.pdb, so the tags of the
// removed row go to the one that stays, as OneLibrary's do.
//
// The file is written once, at the end of the save, for the changes that
// landed, after a cancel too. One that cannot be read or written, has a form
// not known, or is not what it was when the save began, stays as it is byte
// for byte: the merges stand, and the save's summary says so.

// The file, for filesToBackup(), when one of the rows to be removed (ids in
// export.pdb) has a tag in it. The file is read once a save.
std::optional<std::string> tagFileToBackup(SaveContext &ctx, const std::string &pioneerRoot,
                                           const std::vector<std::string> &removedIds);

// From apply(), before anything of the change is written: each removed row's
// id with the one that stays. `label` is that of the change's undo copy.
void moveTagLinksAtTheEnd(SaveContext &ctx, const std::string &pioneerRoot,
                          const std::vector<std::pair<std::string, std::string>> &removedToKept,
                          const std::string &label);

}  // namespace seabass::gui
