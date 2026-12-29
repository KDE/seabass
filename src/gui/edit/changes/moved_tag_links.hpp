// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace seabass::gui
{

class SaveContext;

// The My Tags in PIONEER/rekordbox/exportExt.pdb when a row of export.pdb is
// taken out: players that read that file find a track's tags by the track's id
// in export.pdb. Where another row takes its place, the tags go to that one, as
// OneLibrary's do (#625). Where none does, the track is deleted and they go too
// (#638): a track given its id later would come up with them.
//
// The file is written once, at the end of the save, for the changes that
// landed, after a cancel too. One that cannot be read or written, has a form
// not known, or is not what it was when the save began, stays as it is byte
// for byte: the merges and deletes stand, and the save's summary says so.

// The file, for filesToBackup(), when one of the rows to be removed (ids in
// export.pdb) has a tag in it. The file is read once a save.
std::optional<std::string> tagFileToBackup(SaveContext &ctx, const std::string &pioneerRoot,
                                           const std::vector<std::string> &removedIds);

// From apply(), before anything of the change is written: each removed row's
// id with the one that stays. `label` is that of the change's undo copy.
void moveTagLinksAtTheEnd(SaveContext &ctx, const std::string &pioneerRoot,
                          const std::vector<std::pair<std::string, std::string>> &removedToKept,
                          const std::string &label);

// For rows that are deleted with none in their place. Given after they were
// removed: they count unless the change is rolled back, also when it is
// skipped.
void removeTagLinksAtTheEnd(SaveContext &ctx, const std::string &pioneerRoot, const std::set<std::uint32_t> &removedIds,
                            const std::string &label);

}  // namespace seabass::gui
