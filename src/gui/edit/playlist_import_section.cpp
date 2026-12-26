// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/playlist_import_section.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace seabass::gui
{

namespace
{

using domain::EntryMatch;

// How many folders down the playlist file is: the count of separators.
std::size_t depthOf(const std::string &file)
{
    const auto separator = [](char c) { return c == '/' || c == '\\'; };  // path-ok: a file path on disk, not a playlist path
    return static_cast<std::size_t>(std::count_if(file.begin(), file.end(), separator));
}

PlaylistImportRow rowOf(const FoundPlaylist &found)
{
    PlaylistImportRow row;
    row.file = found.resolved.playlistFile;
    row.name = found.resolved.name;
    row.refusal = found.parsed.refusal;
    row.entriesWithoutFile = found.parsed.entriesWithoutFile;
    if (!row.refusal.empty()) {
        row.ticked = false;
        return row;
    }
    std::unordered_set<std::string> seen;
    for (const domain::ResolvedEntry &e : found.resolved.entries) {
        switch (e.match) {
        case EntryMatch::Exact:
        case EntryMatch::Folded:
        case EntryMatch::ViaLink:
        case EntryMatch::Rebased:
        case EntryMatch::Outside:
            if (!seen.insert(e.sourceFile).second) {
                ++row.duplicates;
                break;
            }
            {
                PlaylistImportMember m;
                m.path = e.sourceFile;
                m.displayTitle = e.entry.displayTitle;
                m.match = e.match;
                m.outsideFolder = e.match == EntryMatch::Outside;
                m.needsCheck = domain::entryNeedsCheck(e.match);
                m.ticked = !m.outsideFolder;
                row.members.push_back(std::move(m));
            }
            break;
        case EntryMatch::Duplicate:
            ++row.duplicates;
            break;
        case EntryMatch::Missing:
        case EntryMatch::Unsure:
        case EntryMatch::Stream:
        case EntryMatch::NestedPlaylist:
            row.problems.push_back({e.entry, e.match, e.unsureOf});
            break;
        }
    }
    return row;
}

}  // namespace

PlaylistImportSection::PlaylistImportSection(std::vector<FoundPlaylist> found, std::set<std::string> takenNameKeys,
                                             std::function<std::string(const std::string &)> pathKey)
{
    if (!pathKey) {
        throw std::invalid_argument("PlaylistImportSection needs a pathKey");
    }
    std::vector<std::tuple<std::size_t, std::string, std::size_t>> order;
    order.reserve(found.size());
    for (std::size_t i = 0; i < found.size(); ++i) {
        const std::string &file = found[i].resolved.playlistFile;
        order.emplace_back(depthOf(file), pathKey(file), i);
    }
    std::sort(order.begin(), order.end());
    m_rows.reserve(found.size());
    for (const auto &[depth, fileKey, i] : order) {
        PlaylistImportRow row = rowOf(found[i]);
        if (row.refusal.empty()) {
            row.name = domain::uniquePlaylistName(row.name, takenNameKeys, pathKey);
            takenNameKeys.insert(pathKey(row.name));
        }
        m_rows.push_back(std::move(row));
    }
}

const std::vector<PlaylistImportRow> &PlaylistImportSection::rows() const
{
    return m_rows;
}

bool PlaylistImportSection::setPlaylistTicked(std::size_t row, bool ticked)
{
    if (row >= m_rows.size() || !m_rows[row].refusal.empty()) {
        return false;
    }
    m_rows[row].ticked = ticked;
    return true;
}

bool PlaylistImportSection::setMemberTicked(std::size_t row, std::size_t member, bool ticked)
{
    if (row >= m_rows.size() || !m_rows[row].refusal.empty() || member >= m_rows[row].members.size()) {
        return false;
    }
    m_rows[row].members[member].ticked = ticked;
    return true;
}

std::vector<std::string> PlaylistImportSection::offeredPaths() const
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const PlaylistImportRow &row : m_rows) {
        if (!row.ticked) {
            continue;
        }
        for (const PlaylistImportMember &m : row.members) {
            if (m.ticked && seen.insert(m.path).second) {
                out.push_back(m.path);
            }
        }
    }
    return out;
}

void PlaylistImportSection::takePlanAnswers(const PlaylistPlanAnswer &answer)
{
    std::map<std::string, std::optional<domain::ImportPlanEntry>> answers;
    for (PlaylistImportRow &row : m_rows) {
        for (PlaylistImportMember &m : row.members) {
            auto it = answers.find(m.path);
            if (it == answers.end()) {
                it = answers.emplace(m.path, answer ? answer(m.path) : std::nullopt).first;
            }
            m.plan = it->second;
        }
    }
}

PlaylistImportCounts PlaylistImportSection::counts() const
{
    PlaylistImportCounts c;
    c.playlists = m_rows.size();
    for (const PlaylistImportRow &row : m_rows) {
        if (!row.refusal.empty()) {
            ++c.playlistsRefused;
        }
        if (!row.ticked) {
            continue;
        }
        ++c.playlistsTicked;
        for (const PlaylistImportMember &m : row.members) {
            c.entries += m.ticked ? 1 : 0;
            c.outsideFolder += m.outsideFolder ? 1 : 0;
            c.outsideTicked += m.outsideFolder && m.ticked ? 1 : 0;
            c.needsCheck += m.needsCheck ? 1 : 0;
        }
        for (const PlaylistImportProblem &p : row.problems) {
            c.missing += p.match == EntryMatch::Missing ? 1 : 0;
            c.unsure += p.match == EntryMatch::Unsure ? 1 : 0;
            c.streams += p.match == EntryMatch::Stream ? 1 : 0;
            c.nested += p.match == EntryMatch::NestedPlaylist ? 1 : 0;
        }
        c.duplicates += row.duplicates;
        c.withoutFile += row.entriesWithoutFile;
    }
    c.tracks = offeredPaths().size();
    return c;
}

}  // namespace seabass::gui
