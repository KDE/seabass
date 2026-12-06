// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "onelibrary_rows_apart.hpp"

#include "onelibrary_rows_fixture.hpp"

namespace seabass::testing
{

std::optional<OneLibraryRowsApart> giveOneLibraryItsOwnAnalysisApart(const std::string &stickRoot,
                                                                    const std::string &rekordboxId, bool addRow)
{
    const auto rows = giveOneLibraryItsOwnAnalysis(stickRoot, rekordboxId, addRow);
    if (!rows) {
        return std::nullopt;
    }
    return OneLibraryRowsApart{rows->shared, rows->own};
}

std::optional<domain::Track> oneLibraryRowWithCuesApart(const std::string &stickRoot, const std::string &contentId)
{
    return oneLibraryRowWithCues(stickRoot, contentId);
}

}  // namespace seabass::testing
