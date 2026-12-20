// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "domain/track.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace seabass::domain
{

// Which of the playlists that read the same this one is, in words:
// "B" in the folder "A", "C" in the folder "B" in "A", or "A/B" at the top
// level. Each title on its own: a folder can be called "A/B" too.
inline std::string playlistPlace(const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return {};
    }
    std::string place = "\"" + titles.back() + "\"";
    if (titles.size() == 1) {
        return place + " at the top level";
    }
    place += " in the folder \"";
    for (std::size_t i = 0; i + 1 < titles.size(); ++i) {
        place += (i == 0 ? "" : "\" in \"") + titles[titles.size() - 2 - i];
    }
    return place + "\"";
}

// A playlist's path with where it is, for a list that holds another one of
// that path: "A/B (top level)", "A/B (B in A)". Says each title, so two of
// one path never get the same. PlaylistChoice takes it for the path.
inline std::string playlistPathAndPlace(const PlaylistMembership &membership)
{
    const std::vector<std::string> &titles = membership.titles;
    if (titles.size() < 2) {
        return titles.empty() ? membership.name : membership.name + " (top level)";
    }
    std::string place;
    for (auto title = titles.rbegin(); title != titles.rend(); ++title) {
        place += (place.empty() ? "" : " in ") + *title;
    }
    return membership.name + " (" + place + ")";
}

// The path of the playlist listed as `name`, given its titles: `name`
// itself, unless that is playlistPathAndPlace()'s of these titles.
inline std::string playlistPathListedAs(const std::string &name, const std::vector<std::string> &titles)
{
    PlaylistMembership membership;
    for (const std::string &title : titles) {
        membership.name += (membership.name.empty() ? "" : "/") + title;
    }
    membership.titles = titles;
    return !titles.empty() && playlistPathAndPlace(membership) == name ? membership.name : name;
}

// Which playlist's tracks a whole-playlist action takes: B in the folder A
// and a top-level "A/B" have one path, and only the titles tell them apart
// (#324). Show it every membership of the stick first (see()); then
// unsure() says whether the path alone, or a library that does not know its
// titles, leaves open which is meant, and holds() which rows are its own. A
// row without titles counts as its own: no library on a stick is read that
// way (playlist_titles_read_test), only the metadata backup is. The path may
// be given as playlistPathAndPlace() has it, which says which.
class PlaylistChoice
{
public:
    PlaylistChoice(std::string path, std::vector<std::string> titles)
        : m_path(std::move(path)), m_titles(std::move(titles))
    {
    }

    void see(const PlaylistMembership &membership)
    {
        if (!reads(membership)) {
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
            m_others.insert(membership.titles);
        }
    }

    bool unsure() const { return !m_others.empty() && (m_titles.empty() || m_untitled); }

    bool holds(const PlaylistMembership &membership) const
    {
        return reads(membership)
            && (m_titles.empty() || membership.titles.empty() || membership.titles == m_titles);
    }

    // The titles of every playlist it could be, where the path alone was
    // given and unsure() says so.
    std::vector<std::vector<std::string>> each() const
    {
        std::vector<std::vector<std::string>> all{m_first};
        all.insert(all.end(), m_others.begin(), m_others.end());
        return all;
    }

private:
    bool reads(const PlaylistMembership &membership) const
    {
        return membership.name == m_path  // path-ok: holds() and see() go on to the titles
            || (m_path.size() > membership.name.size() && m_path.back() == ')' && m_path.starts_with(membership.name)
                && !membership.titles.empty() && playlistPathAndPlace(membership) == m_path);
    }

    std::string m_path;
    std::vector<std::string> m_titles;
    std::vector<std::string> m_first;
    std::set<std::vector<std::string>> m_others;
    bool m_untitled = false;
};

}  // namespace seabass::domain
