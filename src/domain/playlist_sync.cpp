// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_sync.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <set>

namespace seabass::domain
{

namespace
{

// One library, indexed: every file it lists, and each playlist's members,
// by file key. Two rows for one file (OneLibrary keeps those) are one
// member: the playlist either holds the file or it does not.
struct Indexed
{
    std::string format;
    std::map<std::string, const Track *> byKey;
    std::map<std::string, std::map<std::string, const Track *>> membersByPlaylist;
    // Where the library lists each member within the playlist (the lowest
    // position among a file's rows), -1 when its reader could not say. Only used to put additions in the reference's order.
    std::map<std::string, std::map<std::string, int>> positionByPlaylist;
    // Members whose file cannot be told from another, by their exact path:
    // in none of the maps above, which hold the playlist all the same.
    std::map<std::string, std::map<std::string, const Track *>> unsureByPlaylist;
};

// A playlist's members in the library's own order: by position, unknown
// positions last, ties and unknowns by file key (the order before #334).
// Two playlists sharing one name are already merged under that name, so their
// positions mix in this one sort (the save refuses twins anyway, #325).
std::vector<std::pair<std::string, const Track *>> inListOrder(const Indexed &index, const std::string &playlist)
{
    std::vector<std::pair<std::string, const Track *>> out;
    const auto members = index.membersByPlaylist.find(playlist);
    if (members == index.membersByPlaylist.end()) {
        return out;
    }
    const auto &positions = index.positionByPlaylist.at(playlist);
    for (const auto &[k, track] : members->second) {
        out.emplace_back(k, track);
    }
    const auto rank = [&](const std::string &k) {
        const int position = positions.at(k);
        return position < 0 ? std::numeric_limits<int>::max() : position;
    };
    std::stable_sort(out.begin(), out.end(), [&](const auto &a, const auto &b) { return rank(a.first) < rank(b.first); });
    return out;
}

std::vector<Indexed> indexAll(const std::vector<PlaylistCatalog> &catalogs,
                              const std::function<std::string(const std::string &)> &key)
{
    std::vector<Indexed> out;
    for (const auto &catalog : catalogs) {
        Indexed index;
        index.format = catalog.format;
        for (const Track &track : catalog.tracks) {
            if (track.filePath.empty() || !track.streamingSource.empty()) {
                continue;
            }
            const std::string k = key(track.filePath);
            if (k.empty()) {
                for (const auto &membership : track.playlists) {
                    index.membersByPlaylist[membership.name];
                    index.positionByPlaylist[membership.name];
                    index.unsureByPlaylist[membership.name].emplace(track.filePath, &track);
                }
                continue;
            }
            index.byKey.emplace(k, &track);
            for (const auto &membership : track.playlists) {
                index.membersByPlaylist[membership.name].emplace(k, &track);
                // A file listed twice keeps its lowest known position (rows
                // arrive in no particular order); a negative one is unknown.
                const auto [it, inserted] = index.positionByPlaylist[membership.name].emplace(k, membership.position);
                if (!inserted && membership.position >= 0 && (it->second < 0 || membership.position < it->second)) {
                    it->second = membership.position;
                }
            }
        }
        out.push_back(std::move(index));
    }
    return out;
}

// The titles every member's membership of `playlist` agrees on.
std::vector<std::string> titlesOfMembers(const std::map<std::string, const Track *> &members, const std::string &playlist)
{
    std::vector<std::string> titles;
    for (const auto &[k, track] : members) {
        for (const auto &membership : track->playlists) {
            if (membership.name != playlist || membership.titles.empty()) {  // path-ok: none when the titles differ
                continue;
            }
            if (!titles.empty() && titles != membership.titles) {
                return {};
            }
            titles = membership.titles;
        }
    }
    return titles;
}

}  // namespace

struct PlaylistIndex::Data
{
    std::vector<Indexed> indexed;
};

PlaylistIndex::PlaylistIndex(const std::vector<PlaylistCatalog> &catalogs,
                             const std::function<std::string(const std::string &)> &key)
    : m_data(std::make_unique<Data>(Data{indexAll(catalogs, key)}))
{
}

PlaylistIndex::~PlaylistIndex() = default;

bool anotherPlaylist(const PlaylistSide &a, const PlaylistSide &b)
{
    return !a.titles.empty() && !b.titles.empty() && a.titles != b.titles;
}

bool PlaylistDifference::missingSomewhere() const
{
    for (const auto &side : sides) {
        if (!side.hasPlaylist) {
            return true;
        }
    }
    return false;
}

const PlaylistSide *PlaylistDifference::side(const std::string &format) const
{
    for (const auto &s : sides) {
        if (s.format == format) {
            return &s;
        }
    }
    return nullptr;
}

std::vector<PlaylistDifference> findPlaylistDifferences(const std::vector<PlaylistCatalog> &catalogs,
                                                        const std::function<std::string(const std::string &)> &key)
{
    if (catalogs.size() < 2) {
        return {};
    }
    return findPlaylistDifferences(PlaylistIndex(catalogs, key));
}

std::vector<PlaylistDifference> findPlaylistDifferences(const PlaylistIndex &index,
                                                        const std::function<void()> &between)
{
    std::vector<PlaylistDifference> differences;
    const std::vector<Indexed> &indexed = index.data().indexed;
    if (indexed.size() < 2) {
        return differences;
    }
    std::set<std::string> names;
    for (const auto &index : indexed) {
        for (const auto &[name, members] : index.membersByPlaylist) {
            names.insert(name);
        }
    }
    for (const std::string &name : names) {
        if (between) {
            between();
        }
        PlaylistDifference difference;
        difference.name = name;
        bool differs = false;
        std::set<std::string> unsureTracks;
        std::set<std::set<std::string>> unsureSets;  // one set where all agree; none in a library without the playlist
        for (const auto &here : indexed) {
            std::set<std::string> unsureHere;
            const auto unsureMembers = here.unsureByPlaylist.find(name);
            if (unsureMembers != here.unsureByPlaylist.end()) {
                for (const auto &[path, track] : unsureMembers->second) {
                    unsureHere.insert(path);
                }
                unsureTracks.insert(unsureHere.begin(), unsureHere.end());
            }
            unsureSets.insert(unsureHere);
            PlaylistSide side;
            side.format = here.format;
            const auto mine = here.membersByPlaylist.find(name);
            side.hasPlaylist = mine != here.membersByPlaylist.end();
            if (!side.hasPlaylist) {
                differs = true;
                difference.sides.push_back(std::move(side));
                continue;
            }
            side.members = static_cast<int>(mine->second.size() + unsureHere.size());
            side.titles = titlesOfMembers(mine->second.empty() && !unsureHere.empty() ? unsureMembers->second : mine->second,
                                          name);
            std::set<std::string> lacking;
            std::set<std::string> extra;
            std::set<std::string> notEverywhere;
            for (const auto &there : indexed) {
                if (&there == &here) {
                    continue;
                }
                const auto theirs = there.membersByPlaylist.find(name);
                if (theirs == there.membersByPlaylist.end()) {
                    // Still counted against a library without the
                    // playlist: those members are what a copy created
                    // there leaves out.
                    for (const auto &[k, track] : mine->second) {
                        if (!there.byKey.contains(k)) {
                            notEverywhere.insert(k);
                        }
                    }
                    continue;
                }
                for (const auto &[k, track] : theirs->second) {
                    if (here.byKey.contains(k) && !mine->second.contains(k)) {
                        lacking.insert(k);
                    }
                }
                for (const auto &[k, track] : mine->second) {
                    if (!there.byKey.contains(k)) {
                        notEverywhere.insert(k);
                    } else if (!theirs->second.contains(k)) {
                        extra.insert(k);
                    }
                }
            }
            for (const auto &k : lacking) {
                side.lacking.push_back(*here.byKey.at(k));
            }
            for (const auto &k : extra) {
                side.extra.push_back(*mine->second.at(k));
            }
            side.notInEveryLibrary = static_cast<int>(notEverywhere.size());
            differs = differs || !side.lacking.empty() || !side.extra.empty();
            difference.sides.push_back(std::move(side));
        }
        if (unsureSets.size() > 1) {
            difference.unsureTracks = static_cast<int>(unsureTracks.size());
            difference.unsurePaths.assign(unsureTracks.begin(), unsureTracks.end());
        }
        if (differs || difference.unsureTracks > 0) {
            differences.push_back(std::move(difference));
        }
    }
    return differences;
}

namespace
{
std::string folded(const std::string &text)
{
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
    }
    return out;
}
}  // namespace

bool sameSong(const Track &a, const Track &b)
{
    return !a.title.empty() && folded(a.title) == folded(b.title) && folded(a.artist) == folded(b.artist);
}

std::vector<PlaylistAlignment> alignTo(const PlaylistDifference &difference, const std::string &reference,
                                       const std::vector<PlaylistCatalog> &catalogs,
                                       const std::function<std::string(const std::string &)> &key)
{
    return alignTo(difference, reference, PlaylistIndex(catalogs, key));
}

std::vector<PlaylistAlignment> alignTo(const PlaylistDifference &difference, const std::string &reference,
                                       const PlaylistIndex &index)
{
    std::vector<PlaylistAlignment> out;
    const std::vector<Indexed> &indexed = index.data().indexed;
    const Indexed *ref = nullptr;
    for (const auto &index : indexed) {
        if (index.format == reference) {
            ref = &index;
        }
    }
    if (ref == nullptr) {
        return out;
    }
    const auto refMembers = ref->membersByPlaylist.find(difference.name);
    if (refMembers == ref->membersByPlaylist.end()) {
        return out;
    }
    for (const auto &target : indexed) {
        if (&target == ref) {
            continue;
        }
        const auto mine = target.membersByPlaylist.find(difference.name);
        if (mine == target.membersByPlaylist.end()) {
            // A library without the playlist gets it made, holding what
            // the reference's holds that this library lists: once Browse
            // could create playlists (#62) there was no reason left to
            // keep reporting it (Sebastian 2026-10-17: the same rows came
            // back after every save). A member it does not list stays out,
            // counted on the reference's side as notInEveryLibrary.
            PlaylistAlignment alignment;
            alignment.format = target.format;
            alignment.create = true;
            // In the reference playlist's order (#334).
            for (const auto &[k, track] : inListOrder(*ref, difference.name)) {
                if (const auto row = target.byKey.find(k); row != target.byKey.end()) {
                    alignment.add.push_back(*row->second);
                }
            }
            if (!alignment.add.empty()) {
                out.push_back(std::move(alignment));
            }
            continue;
        }
        const PlaylistSide *followed = difference.side(reference);
        const PlaylistSide *own = difference.side(target.format);
        if (followed != nullptr && own != nullptr && anotherPlaylist(*followed, *own)) {
            continue;
        }
        PlaylistAlignment alignment;
        alignment.format = target.format;
        // The target's members the reference does not list at all: left
        // alone, unless one is the old copy of a song being added.
        std::vector<const Track *> unlisted;
        for (const auto &[k, track] : mine->second) {
            if (!ref->byKey.contains(k)) {
                unlisted.push_back(track);
            }
        }
        // Added in the reference's relative order. Where they land in an
        // existing playlist is the writers' business: all three append at
        // the end (appendPlaylistEntries, addToPlaylist,
        // addToEnginePlaylistById); existing members are never moved.
        // A file the reference lists twice is one member, at its first
        // position (unchanged).
        for (const auto &[k, track] : inListOrder(*ref, difference.name)) {
            const auto row = target.byKey.find(k);
            if (row != target.byKey.end() && !mine->second.contains(k)) {
                alignment.add.push_back(*row->second);
                for (auto it = unlisted.begin(); it != unlisted.end(); ++it) {
                    if (sameSong(**it, *row->second)) {
                        alignment.remove.push_back(**it);
                        unlisted.erase(it);
                        ++alignment.replacements;
                        break;
                    }
                }
            }
        }
        for (const auto &[k, track] : mine->second) {
            if (ref->byKey.contains(k) && !refMembers->second.contains(k)) {
                alignment.remove.push_back(*track);
            }
        }
        if (!alignment.add.empty() || !alignment.remove.empty()) {
            out.push_back(std::move(alignment));
        }
    }
    return out;
}

std::optional<std::vector<PlaylistAlignment>> alignFromOneEnginePlaylist(
    const std::vector<PlaylistCatalog> &catalogs, const PlaylistDifference &difference, const std::string &reference,
    std::int64_t engineId, const std::function<std::string(const std::string &)> &key)
{
    if (engineId == 0 || reference == "engine") {
        return std::nullopt;
    }
    std::vector<PlaylistCatalog> narrowed = catalogs;
    for (auto &catalog : narrowed) {
        if (catalog.format != "engine") {
            continue;
        }
        for (auto &track : catalog.tracks) {
            bool unkeyed = false;
            std::erase_if(track.playlists, [&](const PlaylistMembership &m) {
                unkeyed = unkeyed || (m.name == difference.name && m.playlistId == 0);  // path-ok: then by id
                return m.name == difference.name && static_cast<std::int64_t>(m.playlistId) != engineId;  // path-ok: then by id
            });
            if (unkeyed) {
                return std::nullopt;
            }
        }
    }
    const PlaylistIndex one(narrowed, key);
    auto alignments = alignTo(difference, reference, one);
    for (const auto &alignment : alignments) {
        if (alignment.format == "engine" && alignment.create) {
            return std::nullopt;
        }
    }
    return alignments;
}

std::int64_t engineIdNamedBy(const std::vector<EnginePlaylistInfo> &nodes, const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return 0;
    }
    std::int64_t id = 0;
    int named = 0;
    for (const auto &node : nodes) {
        if (node.titles == titles) {
            id = node.id;
            ++named;
        }
    }
    return named == 1 ? id : 0;
}

StagedTwins twinsForStaging(const std::map<std::string, int> &twinsAtScan,
                            const std::map<std::string, std::int64_t> &plannedById, const std::string &reference)
{
    StagedTwins out{twinsAtScan, 0};
    if (const auto planned = plannedById.find(reference); planned != plannedById.end() && planned->second != 0) {
        out.twins.erase("engine");
        out.engineId = planned->second;
    }
    return out;
}

}  // namespace seabass::domain
