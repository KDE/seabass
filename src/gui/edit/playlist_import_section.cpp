// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/playlist_import_section.hpp"

namespace seabass::gui
{

PlaylistImportSection::PlaylistImportSection(std::vector<FoundPlaylist>, std::set<std::string>,
                                             std::function<std::string(const std::string &)>)
{
}

const std::vector<PlaylistImportRow> &PlaylistImportSection::rows() const
{
    return m_rows;
}

bool PlaylistImportSection::setPlaylistTicked(std::size_t, bool)
{
    return false;
}

bool PlaylistImportSection::setMemberTicked(std::size_t, std::size_t, bool)
{
    return false;
}

std::vector<std::string> PlaylistImportSection::offeredPaths() const
{
    return {};
}

void PlaylistImportSection::takePlanAnswers(const PlaylistPlanAnswer &)
{
}

PlaylistImportCounts PlaylistImportSection::counts() const
{
    return {};
}

}  // namespace seabass::gui
