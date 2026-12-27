// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/playlist_import_section.hpp"

#include "application/path_key.hpp"
#include "application/playlist_name_rule.hpp"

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
using domain::ImportVerdict;

// How many folders down the playlist file is: the count of separators.
// The same count for every row on one disk, so only an order.
std::size_t depthOf(const std::string &file)
{
    const auto separator = [](char c) { return c == '/' || c == '\\'; };  // path-ok: a file path on disk, not a playlist path
    return static_cast<std::size_t>(std::count_if(file.begin(), file.end(), separator));
}

// The stick's playlist editing takes a name with its accent stored
// another way for the same name (#512, application::comparePlaylistNames),
// and so does this: the dialog and the save never disagree. Capitals
// still make another name.
std::string sameName(const std::string &name)
{
    return application::playlistNameKey(name);
}

// A file named " .m3u" or "...m3u" gives no name a person can read. The
// spaces at either end go, as Browse's New Playlist drops them.
std::string readableName(const std::string &stem)
{
    if (stem.find_first_not_of(" \t.") == std::string::npos) {
        return FallbackPlaylistName;
    }
    const auto first = stem.find_first_not_of(" \t");
    const auto last = stem.find_last_not_of(" \t");
    return stem.substr(first, last - first + 1);
}

// The plan puts the file on the stick, or finds it there.
bool goesIn(const domain::ImportPlanEntry &plan)
{
    return plan.verdict == ImportVerdict::Import || plan.verdict == ImportVerdict::AlreadyOnStick
        || plan.verdict == ImportVerdict::OfferedTwice;
}

// Where the plan has the file on the stick already, absolute: the copy
// it found (AlreadyOnStick), or the file itself used in place (#494).
// Empty for every other answer, and for one in place without the root.
std::string stickPathOf(const domain::ImportPlanEntry &plan, const std::string &stickRoot)
{
    if (plan.verdict == ImportVerdict::AlreadyOnStick) {
        return plan.existingPath;
    }
    if (plan.verdict == ImportVerdict::Import && plan.inPlace && !stickRoot.empty() && !plan.destination.empty()) {
        const bool slash = stickRoot.back() == '/';
        return stickRoot + (slash ? "" : "/") + plan.destination;  // path-ok: a file path on the stick, not a playlist path
    }
    return {};
}

PlaylistImportRow rowOf(const FoundPlaylist &found)
{
    PlaylistImportRow row;
    row.file = found.resolved.playlistFile;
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
    // "No tracks found": nothing to make a playlist of.
    row.ticked = !row.members.empty();
    return row;
}

// Something to import: a member, and once the plan is given one it has
// an answer for.
bool canTick(const PlaylistImportRow &row, bool planGiven)
{
    return row.refusal.empty() && !row.alreadyOnStick
           && std::any_of(row.members.begin(), row.members.end(), [planGiven](const PlaylistImportMember &m) {
                  return !planGiven || m.plan.has_value();
              });
}

}  // namespace

PlaylistImportSection::PlaylistImportSection(std::vector<FoundPlaylist> found, std::vector<StickPlaylistNode> stickTopLevel,
                                             std::function<std::string(const std::string &)> pathKey)
    : m_pathKey(std::move(pathKey))
    , m_stick(std::move(stickTopLevel))
{
    if (!m_pathKey) {
        throw std::invalid_argument("PlaylistImportSection needs a pathKey");
    }
    std::vector<std::tuple<std::size_t, std::string, std::string, std::size_t>> order;
    order.reserve(found.size());
    for (std::size_t i = 0; i < found.size(); ++i) {
        const std::string &file = found[i].resolved.playlistFile;
        order.emplace_back(depthOf(file), m_pathKey(file), file, i);
    }
    std::sort(order.begin(), order.end());
    std::set<std::string> wanted;
    std::set<std::string> wantedOrOnStick;
    for (const StickPlaylistNode &node : m_stick) {
        wantedOrOnStick.insert(sameName(node.name));
    }
    m_rows.reserve(found.size());
    m_baseNames.reserve(found.size());
    for (const auto &[depth, fileKey, file, i] : order) {
        PlaylistImportRow row = rowOf(found[i]);
        // Composed: a Mac's FAT or exFAT lists names decomposed, and a
        // decomposed "Café" would be a second playlist that looks like the
        // stick's own.
        const std::string base = readableName(application::composedPathSpelling(found[i].resolved.name));
        if (row.refusal.empty()) {
            // A number only this import needs is one the stick has not got
            // either: "Set (2)" never asks to be added to the stick's own.
            row.wantedName =
                wanted.count(sameName(base)) == 0 ? base : domain::uniquePlaylistName(base, wantedOrOnStick, sameName);
            wanted.insert(sameName(row.wantedName));
            wantedOrOnStick.insert(sameName(row.wantedName));
            // The stick's nodes of that name, its accent stored either way
            // (#512). One per library is one playlist, which each library
            // may spell its own way: "Add the missing tracks" adds them to
            // it in each, under that library's spelling. Two in one library
            // are two that look the same, and only a second one is offered.
            std::map<std::string, int> nodesIn;
            const StickPlaylistNode *exact = nullptr;
            const StickPlaylistNode *first = nullptr;
            for (const StickPlaylistNode &node : m_stick) {
                if (application::comparePlaylistNames(node.name, row.wantedName) != application::PlaylistNameMatch::Same) {
                    continue;
                }
                first = first ? first : &node;
                exact = node.name == row.wantedName ? &node : exact;
                row.stickNodeIsFolder = row.stickNodeIsFolder || node.folder;
                for (const std::string &library : node.libraries) {
                    row.stickSpelledTwoWays = row.stickSpelledTwoWays || ++nodesIn[library] > 1;
                }
            }
            if (first) {
                row.stickName = (exact ? exact : first)->name;
            }
        }
        m_userTicked.push_back(row.ticked);
        m_rows.push_back(std::move(row));
        m_baseNames.push_back(base);
    }
    settle();
}

// The names that follow from the answers and the facts handed in. The
// second names depend on no answer: every clash row reserves its own, in
// row order, so they come out the same whatever order the answers come in.
void PlaylistImportSection::settle()
{
    ++m_settles;
    std::set<std::string> taken;
    for (const StickPlaylistNode &node : m_stick) {
        taken.insert(sameName(node.name));
    }
    for (const PlaylistImportRow &row : m_rows) {
        if (row.refusal.empty()) {
            taken.insert(sameName(row.wantedName));
        }
    }
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        PlaylistImportRow &row = m_rows[i];
        if (!row.refusal.empty()) {
            continue;
        }
        row.alreadyOnStick = false;
        if (!row.stickName.empty()) {
            row.secondName = domain::uniquePlaylistName(m_baseNames[i], taken, sameName);
            taken.insert(sameName(row.secondName));
            const auto contents = m_stickContents.find(row.stickName);
            if (!row.stickNodeIsFolder && !row.stickSpelledTwoWays && contents != m_stickContents.end()
                && !row.members.empty()) {
                row.alreadyOnStick = std::all_of(row.members.begin(), row.members.end(), [&](const PlaylistImportMember &m) {
                    const std::string onStick = m.plan ? stickPathOf(*m.plan, m_stickRoot) : std::string();
                    return !onStick.empty() && contents->second.count(m_pathKey(onStick)) > 0;
                });
            }
        }
        // The person's own tick, unless the row cannot be ticked now.
        row.ticked = m_userTicked[i] && canTick(row, m_planGiven);
        row.nothingToAdd = std::none_of(row.members.begin(), row.members.end(), [](const PlaylistImportMember &m) {
            return m.ticked && m.plan && goesIn(*m.plan);
        });

        if (row.stickName.empty()) {
            row.name = row.wantedName;
        } else if (row.alreadyOnStick || row.answer == StickClashAnswer::AddMissing) {
            row.name = row.stickName;
        } else if (row.answer == StickClashAnswer::NewName) {
            row.name = row.secondName;
        } else {
            row.name.clear();
        }
    }
}

const std::vector<PlaylistImportRow> &PlaylistImportSection::rows() const
{
    return m_rows;
}

bool PlaylistImportSection::setPlaylistTicked(std::size_t row, bool ticked)
{
    if (row >= m_rows.size() || !canTick(m_rows[row], m_planGiven)) {
        return false;
    }
    m_userTicked[row] = ticked;
    settle();
    return true;
}

bool PlaylistImportSection::setMemberTicked(std::size_t row, std::size_t member, bool ticked)
{
    if (row >= m_rows.size() || member >= m_rows[row].members.size()) {
        return false;
    }
    m_rows[row].members[member].ticked = ticked;
    settle();
    return true;
}

bool PlaylistImportSection::setOutsideTicked(bool ticked)
{
    bool any = false;
    for (std::size_t r = 0; r < m_rows.size(); ++r) {
        for (std::size_t m = 0; m < m_rows[r].members.size(); ++m) {
            if (m_rows[r].members[m].outsideFolder) {
                m_rows[r].members[m].ticked = ticked;
                any = true;
            }
        }
    }
    if (any) {
        settle();
    }
    return any;
}

bool PlaylistImportSection::setStickAnswer(std::size_t row, StickClashAnswer answer)
{
    if (row >= m_rows.size()) {
        return false;
    }
    PlaylistImportRow &r = m_rows[row];
    if (r.stickName.empty() || r.alreadyOnStick
        || ((r.stickNodeIsFolder || r.stickSpelledTwoWays) && answer == StickClashAnswer::AddMissing)) {
        return false;
    }
    r.answer = answer;
    settle();
    return true;
}

bool PlaylistImportSection::ready() const
{
    return m_planGiven && m_contentsGiven && std::none_of(m_rows.begin(), m_rows.end(), [](const PlaylistImportRow &r) {
        return r.ticked && !r.nothingToAdd && !r.stickName.empty() && r.answer == StickClashAnswer::Ask;
    });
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

std::vector<std::string> PlaylistImportSection::outsidePathsTicked() const
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const PlaylistImportRow &row : m_rows) {
        if (!row.ticked) {
            continue;
        }
        for (const PlaylistImportMember &m : row.members) {
            if (m.ticked && m.outsideFolder && seen.insert(m.path).second) {
                out.push_back(m.path);
            }
        }
    }
    return out;
}

std::vector<PlaylistToWrite> PlaylistImportSection::playlistsToWrite() const
{
    std::vector<PlaylistToWrite> out;
    if (!ready()) {
        return out;
    }
    for (const PlaylistImportRow &row : m_rows) {
        if (!row.ticked || row.nothingToAdd || row.alreadyOnStick || row.name.empty()) {
            continue;
        }
        PlaylistToWrite list;
        list.name = row.name;
        list.addToStick = !row.stickName.empty() && row.answer == StickClashAnswer::AddMissing;
        for (const PlaylistImportMember &m : row.members) {
            // A possible duplicate too: imported all the same later, it goes
            // in at its place (the staging leaves it out until then, saying so).
            if (m.ticked && m.plan
                && (goesIn(*m.plan) || m.plan->verdict == ImportVerdict::PossibleDuplicate)) {
                list.sources.push_back(m.plan->offered.file.filePath);
            }
        }
        out.push_back(std::move(list));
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
    m_planGiven = true;
    settle();
}

void PlaylistImportSection::takeStickPlaylistContents(std::map<std::string, std::set<std::string>> trackKeysByName,
                                                      std::string stickRoot)
{
    m_stickContents = std::move(trackKeysByName);
    m_stickRoot = std::move(stickRoot);
    m_contentsGiven = true;
    settle();
}

PlaylistImportCounts PlaylistImportSection::counts() const
{
    std::vector<std::size_t> all(m_rows.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        all[i] = i;
    }
    return countsOver(all, false);
}

PlaylistImportCounts PlaylistImportSection::countsOf(std::size_t row) const
{
    return row < m_rows.size() ? countsOver({row}, true) : PlaylistImportCounts{};
}

PlaylistImportCounts PlaylistImportSection::countsOver(const std::vector<std::size_t> &rows, bool unticked) const
{
    PlaylistImportCounts c;
    c.playlists = rows.size();
    // Per file over the ticked rows: ticked in any of them, outside,
    // marked, and the plan's answer (one per file).
    struct File
    {
        bool ticked = false;
        bool outside = false;
        bool check = false;
        const std::optional<domain::ImportPlanEntry> *plan = nullptr;
    };
    std::map<std::string, File> files;
    for (const std::size_t i : rows) {
        const PlaylistImportRow &row = m_rows[i];
        c.playlistsRefused += row.refusal.empty() ? 0 : 1;
        const bool made = row.ticked && !row.nothingToAdd;
        c.playlistsNoTracks += row.refusal.empty() && row.nothingToAdd && (row.members.empty() || row.ticked) ? 1 : 0;
        c.playlistsAlreadyOnStick += row.alreadyOnStick ? 1 : 0;
        c.playlistsTicked += made ? 1 : 0;
        if (!row.ticked && !unticked) {
            continue;
        }
        if (made && !row.stickName.empty()) {
            ++c.clashes;
            c.clashesOpen += row.answer == StickClashAnswer::Ask ? 1 : 0;
        }
        for (const PlaylistImportMember &m : row.members) {
            File &f = files[m.path];
            f.ticked = f.ticked || m.ticked;
            f.outside = f.outside || m.outsideFolder;
            f.check = f.check || m.needsCheck;
            f.plan = &m.plan;
            c.entries += m.ticked && m.plan && goesIn(*m.plan) ? 1 : 0;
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
    for (const auto &[path, f] : files) {
        c.outsideFolder += f.outside ? 1 : 0;
        c.outsideTicked += f.outside && f.ticked ? 1 : 0;
        c.needsCheck += f.check && f.ticked ? 1 : 0;
        if (!f.ticked) {
            c.tracksUnticked += f.outside ? 0 : 1;
        } else if (!*f.plan) {
            ++c.tracksUnanswered;
        } else if (goesIn(**f.plan)) {
            ++c.tracks;
        } else {
            ++c.tracksNotImported;
        }
    }
    return c;
}

}  // namespace seabass::gui
