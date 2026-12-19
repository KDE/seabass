// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "domain/track.hpp"

#include <string>
#include <utility>
#include <vector>

namespace seabass::domain
{

// Which playlist's tracks a whole-playlist action takes: B in the folder A
// and a top-level "A/B" have one path, and only the titles tell them apart
// (#324). Show it every membership of the stick first (see()); then
// unsure() says whether the path alone, or a library that does not know its
// titles, leaves open which is meant, and holds() which rows are its own. A
// row without titles counts as its own: no library on a stick is read that
// way (playlist_titles_read_test), only the metadata backup is.
class PlaylistChoice
{
public:
    PlaylistChoice(std::string path, std::vector<std::string> titles)
        : m_path(std::move(path)), m_titles(std::move(titles))
    {
    }

    void see(const PlaylistMembership &membership)
    {
        if (membership.name != m_path) {
            return;
        }
        if (membership.titles.empty()) {
            m_untitled = true;
            return;
        }
        const std::vector<std::string> &wanted = m_titles.empty() ? m_first : m_titles;
        if (wanted.empty()) {
            m_first = membership.titles;
        } else if (membership.titles != wanted) {
            m_another = true;
        }
    }

    bool unsure() const { return m_another && (m_titles.empty() || m_untitled); }

    bool holds(const PlaylistMembership &membership) const
    {
        return membership.name == m_path
            && (m_titles.empty() || membership.titles.empty() || membership.titles == m_titles);
    }

private:
    std::string m_path;
    std::vector<std::string> m_titles;
    std::vector<std::string> m_first;
    bool m_another = false;
    bool m_untitled = false;
};

}  // namespace seabass::domain
