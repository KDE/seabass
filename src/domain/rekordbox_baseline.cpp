// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/rekordbox_baseline.hpp"

#include "domain/cue_tolerance.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/junk_cue.hpp"
#include "domain/playlists_renamed_here.hpp"

#include <algorithm>
#include <concepts>
#include <cstdio>
#include <charconv>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace seabass::domain
{

namespace
{

// The whole of `text` as a number, or nothing: "12x" and "" are not 12.
template<std::integral Number>
std::optional<Number> wholeNumber(std::string_view text)
{
    Number value{};
    const auto *end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (text.empty() || result.ec != std::errc() || result.ptr != end) {
        return std::nullopt;
    }
    return value;
}

// Splits off the first field of `rest` at ':' and advances `rest` past it;
// nullopt when there is no ':' left.
std::optional<std::string_view> takeField(std::string_view &rest)
{
    const auto colon = rest.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const auto field = rest.substr(0, colon);
    rest.remove_prefix(colon + 1);
    return field;
}

}  // namespace

void BaselineTrackIndex::invalidate() const noexcept
{
    std::lock_guard lock(m_mutex);
    m_built = false;
    m_data = nullptr;
    m_size = 0;
    m_rows.clear();
}

void BaselineTrackIndex::buildLocked(const std::vector<BaselineTrack> &tracks) const
{
    m_rows.clear();
    m_rows.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        m_rows[tracks[i].pathKey].push_back(i);
    }
    m_data = tracks.data();
    m_size = tracks.size();
    m_built = true;
}

const std::vector<std::size_t> &BaselineTrackIndex::rowsOf(const std::vector<BaselineTrack> &tracks,
                                                           const std::string &pathKey) const
{
    static const std::vector<std::size_t> none;
    std::lock_guard lock(m_mutex);
    if (!m_built || m_data != tracks.data() || m_size != tracks.size()) {
        buildLocked(tracks);
    }
    auto it = m_rows.find(pathKey);
    if (it != m_rows.end() && tracks[it->second.front()].pathKey != pathKey) {
        // The rows moved under the index without their count changing.
        buildLocked(tracks);
        it = m_rows.find(pathKey);
    }
    return it == m_rows.end() ? none : it->second;
}

const std::vector<std::size_t> &RekordboxBaseline::trackRowsOf(const std::string &pathKey) const
{
    return trackIndex.rowsOf(tracks, pathKey);
}

const BaselineTrack *RekordboxBaseline::findTrack(const std::string &pathKey) const
{
    const auto &rows = trackRowsOf(pathKey);
    return rows.empty() ? nullptr : &tracks[rows.front()];
}

const BaselinePlaylist *RekordboxBaseline::findPlaylist(std::uint32_t id) const
{
    const auto it = std::find_if(playlists.begin(), playlists.end(), [&](const BaselinePlaylist &p) {
        return p.id == id;
    });
    return it == playlists.end() ? nullptr : &*it;
}

const BaselinePlaylist *RekordboxBaseline::findPlaylistByPath(const std::string &path) const
{
    const auto it = std::find_if(playlists.begin(), playlists.end(), [&](const BaselinePlaylist &p) {
        return p.path == path;
    });
    return it == playlists.end() ? nullptr : &*it;
}

RekordboxBaseline baselineFrom(const std::vector<Track> &rekordbox, const std::vector<PlaylistInfo> &playlists,
                               std::uint64_t pdbSequence,
                               const std::function<std::string(const std::string &)> &stickRelativeOf,
                               const std::function<std::string(const std::string &)> &pathKeyOf, BaselineGaps *gaps)
{
    RekordboxBaseline baseline;
    baseline.pdbSequence = pdbSequence;

    std::unordered_map<std::string, std::size_t> playlistIndexByPath;
    std::unordered_map<std::uint32_t, std::size_t> playlistIndexById;
    baseline.playlists.reserve(playlists.size());
    // Each playlist's parent: the node its parentId names, where the
    // reader gave one, since two folders can share a path (#324). Without
    // one, the parent path: from the titles when the reader gave them,
    // since a title may hold a "/" and cutting the path there finds no
    // parent or the wrong one (#327).
    std::vector<std::string> parentPaths;
    parentPaths.reserve(playlists.size());
    for (const auto &info : playlists) {
        std::string parent;
        if (info.parentId != 0) {
            // Found by id below.
        } else if (info.titles.size() > 1) {
            for (std::size_t i = 0; i + 1 < info.titles.size(); ++i) {
                parent += (i ? "/" : "") + info.titles[i];
            }
        }
        // Neither id nor titles: at the top level as far as anyone knows
        // (rekordboxPlaylistTree gives both).
        parentPaths.push_back(std::move(parent));
        BaselinePlaylist playlist;
        playlist.id = info.id;
        playlist.folder = info.folder;
        playlist.path = info.path;
        playlistIndexByPath.emplace(info.path, baseline.playlists.size());
        playlistIndexById.emplace(info.id, baseline.playlists.size());
        baseline.playlists.push_back(std::move(playlist));
    }
    for (std::size_t p = 0; p < baseline.playlists.size(); ++p) {
        auto &playlist = baseline.playlists[p];
        if (const std::uint32_t parentId = playlists[p].parentId; parentId != 0) {
            if (const auto it = playlistIndexById.find(parentId); it != playlistIndexById.end()) {
                playlist.parentId = parentId;
            } else if (gaps) {
                gaps->orphanPlaylists.push_back(playlist.path);
            }
            continue;
        }
        const std::string &parent = parentPaths[p];
        if (parent.empty()) {
            continue;
        }
        const auto it = playlistIndexByPath.find(parent);
        if (it == playlistIndexByPath.end()) {
            if (gaps) {
                gaps->orphanPlaylists.push_back(playlist.path);
            }
            continue;
        }
        playlist.parentId = baseline.playlists[it->second].id;
    }

    // Members gathered with their position and the order they were met,
    // sorted once all tracks are in.
    std::vector<std::vector<MemberEntry>> entries(baseline.playlists.size());
    std::size_t seen = 0;

    baseline.tracks.reserve(rekordbox.size());
    for (const auto &track : rekordbox) {
        const std::string relative = stickRelativeOf(track.filePath);
        const std::string key = relative.empty() ? std::string() : pathKeyOf(relative);
        if (key.empty()) {
            if (gaps) {
                gaps->unkeyedTracks.push_back(track.sourceId);
            }
            continue;
        }

        BaselineTrack row;
        row.pathKey = key;
        row.stickRelativePath = relative;
        row.analysisFile = track.analysisFile;
        row.pdbId = wholeNumber<std::uint32_t>(track.sourceId).value_or(0);
        row.rating = track.rating;
        row.ratingOrigin = ValueOrigin::Unknown;
        row.comment = track.comment;
        row.bpm = track.bpm;
        row.durationMs = std::llround(track.durationSeconds * 1000.0);
        if (track.masterIdsRead) {
            row.maker = track.masterContentId != 0 && track.masterDbId != 0 ? BaselineTrack::Maker::Rekordbox
                : track.masterContentId == 0 && track.masterDbId == 0      ? BaselineTrack::Maker::Seabass
                                                                            : BaselineTrack::Maker::Mixed;
        }
        row.cues.reserve(track.cues.size());
        for (const auto &cue : track.cues) {
            row.cues.push_back(BaselineCue{cue, ValueOrigin::Unknown});
        }
        baseline.tracks.push_back(std::move(row));

        for (const auto &membership : track.playlists) {
            // By id where the reader gave one: two playlists can share a
            // path, and by name every entry would land on the first.
            std::optional<std::size_t> index;
            if (const auto byId = playlistIndexById.find(membership.playlistId);
                membership.playlistId != 0 && byId != playlistIndexById.end()) {
                index = byId->second;
            } else if (const auto byPath = playlistIndexByPath.find(membership.name);
                       byPath != playlistIndexByPath.end()) {
                index = byPath->second;
            }
            if (!index || baseline.playlists[*index].folder) {
                if (gaps) {
                    gaps->unknownMemberships.push_back(track.sourceId + " in " + membership.name);
                }
                continue;
            }
            entries[*index].push_back(MemberEntry{membership.position, seen++, key});
        }
    }

    for (std::size_t i = 0; i < entries.size(); ++i) {
        baseline.playlists[i].members = orderedMembers(std::move(entries[i]));
    }
    return baseline;
}

namespace
{
const std::string ForEither = "not known ";

void rekeyOrigin(std::map<std::string, std::string> &out, const std::string &text, const std::string &state,
                 const std::function<std::string(const std::string &)> &keyNow,
                 const std::map<std::string, std::set<std::string>> &keysNow);
}  // namespace

std::string declinedForEither(const std::string &state)
{
    return ForEither + state;
}

RekordboxBaseline rekeyed(RekordboxBaseline record,
                          const std::function<std::string(const std::string &)> &pathKeyOf)
{
    std::map<std::string, std::set<std::string>> keysNow;  // by the key a row had
    bool changed = false;
    for (auto &track : record.tracks) {
        std::string key = track.stickRelativePath.empty() ? std::string() : pathKeyOf(track.stickRelativePath);
        if (key.empty()) {
            key = track.pathKey;
        }
        keysNow[track.pathKey].insert(key);
        if (key != track.pathKey) {
            track.pathKey = std::move(key);
            changed = true;
        }
    }
    if (!changed) {
        return record;
    }
    record.trackIndex.invalidate();
    // Empty where the key is now several; a key of no row stays.
    const auto keyNow = [&keysNow](const std::string &key) {
        const auto it = keysNow.find(key);
        if (it == keysNow.end()) {
            return key;
        }
        return it->second.size() == 1 ? *it->second.begin() : std::string();
    };
    std::map<std::string, std::string> declined;
    std::map<std::string, std::string> notKnown;
    const auto noteNotKnown = [&](std::uint32_t playlistId, const std::string &key) {
        for (const std::string &own : keysNow.at(key)) {
            notKnown.emplace(memberItemKey(playlistId, own), MemberNotKnown);
        }
    };
    for (auto &playlist : record.playlists) {
        for (auto &member : playlist.members) {
            std::string key = keyNow(member);
            if (key.empty() && !member.empty()) {
                noteNotKnown(playlist.id, member);
            }
            member = std::move(key);
        }
        std::erase_if(playlist.members, [](const std::string &member) { return member.empty(); });
    }
    for (const auto &[text, state] : record.declined) {
        if (isItemOriginKey(text) || leftOpenItem(text)) {
            rekeyOrigin(declined, text, state, keyNow, keysNow);
            continue;
        }
        std::string renamed = text;
        if (auto item = parseItemKey(text)) {
            if (!item->pathKey.empty()) {
                const std::string was = std::exchange(item->pathKey, keyNow(item->pathKey));
                if (item->pathKey.empty() && item->kind == ItemKey::Kind::Member) {
                    noteNotKnown(item->playlistId, was);
                } else if (item->pathKey.empty() && state.rfind("kept ", 0) != 0) {
                    // Not Engine's rating kept over rekordbox's
                    // (keptRatingAnswer): it writes by itself, so it asks anew.
                    const bool either = state.rfind("written ", 0) != 0 && state.rfind(ForEither, 0) != 0;
                    for (const std::string &own : keysNow.at(was)) {
                        item->pathKey = own;
                        notKnown.emplace(itemKey(*item), either ? declinedForEither(state) : state);
                    }
                    item->pathKey.clear();
                }
                renamed = item->pathKey.empty() ? std::string() : itemKey(*item);
            }
        } else if (text.rfind("analysis:", 0) == 0) {
            // "analysis:<part>:<pathKey>", the planner's analysisItemKey.
            if (const auto colon = text.find(':', 9); colon != std::string::npos) {
                const std::string key = keyNow(text.substr(colon + 1));
                renamed = key.empty() ? std::string() : text.substr(0, colon + 1) + key;
            }
        }
        if (!renamed.empty()) {
            declined.emplace(std::move(renamed), state);
        }
    }
    declined.merge(notKnown);
    record.declined = std::move(declined);
    return record;
}

std::vector<std::string> orderedMembers(std::vector<MemberEntry> entries)
{
    // `seen` keeps the reader's order among ties, so this needs no stable
    // sort.
    std::sort(entries.begin(), entries.end(), [](const MemberEntry &a, const MemberEntry &b) {
        const bool aUnknown = a.position < 0;
        const bool bUnknown = b.position < 0;
        if (aUnknown != bUnknown) {
            return bUnknown;
        }
        if (!aUnknown && a.position != b.position) {
            return a.position < b.position;
        }
        return a.seen < b.seen;
    });
    std::vector<std::string> members;
    members.reserve(entries.size());
    for (auto &entry : entries) {
        members.push_back(std::move(entry.pathKey));
    }
    return members;
}

std::vector<std::string> firstOccurrences(const std::vector<std::string> &keys)
{
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto &key : keys) {
        if (seen.insert(key).second) {
            out.push_back(key);
        }
    }
    return out;
}

std::optional<int> effectiveRating(std::optional<int> rating)
{
    return rating && *rating > 0 ? rating : std::nullopt;
}

std::string itemKey(const ItemKey &key)
{
    switch (key.kind) {
    case ItemKey::Kind::Track:
        return "track:" + key.pathKey;
    case ItemKey::Kind::Playlist:
        return "playlist:" + std::to_string(key.playlistId);
    case ItemKey::Kind::Member:
        return "member:" + std::to_string(key.playlistId) + ":" + key.pathKey;
    case ItemKey::Kind::Order:
        return "order:" + std::to_string(key.playlistId);
    case ItemKey::Kind::Rating:
        return "rating:" + key.pathKey;
    case ItemKey::Kind::Comment:
        return "comment:" + key.pathKey;
    case ItemKey::Kind::HotCue:
        return "cue:hot:" + std::to_string(key.pad) + ":" + key.pathKey;
    case ItemKey::Kind::MemoryCue:
        return "cue:memory:" + std::to_string(key.positionMs) + ":" + key.pathKey;
    case ItemKey::Kind::MemoryLoop:
        return "cue:loop:" + std::to_string(key.positionMs) + ":" + key.pathKey;
    }
    return {};
}

std::optional<ItemKey> parseItemKey(const std::string &text)
{
    std::string_view rest(text);
    const auto head = takeField(rest);
    if (!head) {
        return std::nullopt;
    }
    ItemKey key;
    if (*head == "playlist" || *head == "order") {
        const auto id = wholeNumber<std::uint32_t>(rest);
        if (!id) {
            return std::nullopt;
        }
        key.kind = *head == "playlist" ? ItemKey::Kind::Playlist : ItemKey::Kind::Order;
        key.playlistId = *id;
        return key;
    }
    if (*head == "track" || *head == "rating" || *head == "comment") {
        key.kind = *head == "track" ? ItemKey::Kind::Track
            : *head == "rating"     ? ItemKey::Kind::Rating
                                    : ItemKey::Kind::Comment;
    } else if (*head == "member") {
        const auto idField = takeField(rest);
        const auto id = idField ? wholeNumber<std::uint32_t>(*idField) : std::nullopt;
        if (!id) {
            return std::nullopt;
        }
        key.kind = ItemKey::Kind::Member;
        key.playlistId = *id;
    } else if (*head == "cue") {
        const auto kind = takeField(rest);
        const auto numberField = kind ? takeField(rest) : std::nullopt;
        if (!numberField) {
            return std::nullopt;
        }
        if (*kind == "hot") {
            const auto pad = wholeNumber<int>(*numberField);
            if (!pad || *pad < 1) {
                return std::nullopt;
            }
            key.kind = ItemKey::Kind::HotCue;
            key.pad = *pad;
        } else if (*kind == "memory" || *kind == "loop") {
            const auto ms = wholeNumber<std::int64_t>(*numberField);
            if (!ms) {
                return std::nullopt;
            }
            key.kind = *kind == "memory" ? ItemKey::Kind::MemoryCue : ItemKey::Kind::MemoryLoop;
            key.positionMs = *ms;
        } else {
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    if (rest.empty()) {
        return std::nullopt;
    }
    key.pathKey = std::string(rest);
    return key;
}

std::string trackItemKey(const std::string &pathKey)
{
    return itemKey(ItemKey{ItemKey::Kind::Track, pathKey});
}

std::string playlistItemKey(std::uint32_t id)
{
    ItemKey key;
    key.kind = ItemKey::Kind::Playlist;
    key.playlistId = id;
    return itemKey(key);
}

std::string memberItemKey(std::uint32_t playlistId, const std::string &pathKey)
{
    ItemKey key{ItemKey::Kind::Member, pathKey};
    key.playlistId = playlistId;
    return itemKey(key);
}

std::string orderItemKey(std::uint32_t playlistId)
{
    ItemKey key;
    key.kind = ItemKey::Kind::Order;
    key.playlistId = playlistId;
    return itemKey(key);
}

std::string ratingItemKey(const std::string &pathKey)
{
    return itemKey(ItemKey{ItemKey::Kind::Rating, pathKey});
}

std::string commentItemKey(const std::string &pathKey)
{
    return itemKey(ItemKey{ItemKey::Kind::Comment, pathKey});
}

std::string cueItemKey(const std::string &pathKey, const CuePoint &cue)
{
    ItemKey key{ItemKey::Kind::HotCue, pathKey};
    if (cue.kind == CuePoint::Kind::Hot) {
        key.pad = cue.hotCueNumber;
    } else {
        key.kind = cue.isLoop ? ItemKey::Kind::MemoryLoop : ItemKey::Kind::MemoryCue;
        key.positionMs = std::llround(cue.positionMs);
    }
    return itemKey(key);
}

std::string reusedPlaylistItemKey(std::uint32_t id, const std::string &recordedPath)
{
    return "reused:" + std::to_string(id) + ":" + recordedPath;
}

std::optional<ReusedPlaylistKey> parseReusedPlaylistItemKey(const std::string &text)
{
    std::string_view rest(text);
    const auto head = takeField(rest);
    if (!head || *head != "reused") {
        return std::nullopt;
    }
    const auto idField = takeField(rest);
    const auto id = idField ? wholeNumber<std::uint32_t>(*idField) : std::nullopt;
    if (!id || rest.empty()) {
        return std::nullopt;
    }
    return ReusedPlaylistKey{*id, std::string(rest)};
}

namespace
{

constexpr std::string_view SeabassHead = "seabass:";
constexpr std::string_view UnknownHead = "seabass-unknown:";
constexpr std::string_view OpenHead = "open:";
constexpr std::string_view UnknownTrackMark = "unknown";
constexpr std::string_view UnknownPlaylistLine = "playlist";
constexpr std::string_view UnknownEntriesLine = "entries";

std::string unknownTrackKey(const std::string &pathKey)
{
    return std::string(UnknownHead) + trackItemKey(pathKey);
}

std::string unknownPlaylistKey(std::uint32_t id)
{
    return std::string(UnknownHead) + playlistItemKey(id);
}

// One playlist's seabass-unknown: line.
struct UnknownOfPlaylist
{
    bool playlist = false;
    std::vector<std::string> entries;  // in the order written, each once

    bool empty() const { return !playlist && entries.empty(); }
};

UnknownOfPlaylist parseUnknownOfPlaylist(std::string_view text)
{
    UnknownOfPlaylist out;
    bool first = true;
    while (true) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        if (first) {
            out.playlist = line == UnknownPlaylistLine;
            first = false;
        } else if (!line.empty()) {
            out.entries.emplace_back(line);
        }
        if (end == std::string_view::npos) {
            break;
        }
        text.remove_prefix(end + 1);
    }
    return out;
}

std::string unknownOfPlaylistText(const UnknownOfPlaylist &unknown)
{
    std::string out(unknown.playlist ? UnknownPlaylistLine : UnknownEntriesLine);
    for (const auto &entry : unknown.entries) {
        out += '\n';
        out += entry;
    }
    return out;
}

bool structureKind(ItemKey::Kind kind)
{
    return kind == ItemKey::Kind::Track || kind == ItemKey::Kind::Playlist || kind == ItemKey::Kind::Member;
}

// Whether the record can say who put each of its items there.
bool knowsOrigins(const RekordboxBaseline *record)
{
    return record && record->marksOwnAdditions && !record->authorUnknown;
}

// Takes out the origin of every track, playlist and entry the record no
// longer has: an item's origin goes with it.
void pruneItemOrigins(RekordboxBaseline &record)
{
    std::map<std::uint32_t, std::unordered_set<std::string>> members;  // each playlist's, built once
    const auto hasMember = [&](std::uint32_t id, const std::string &pathKey) {
        const auto [it, fresh] = members.try_emplace(id);
        if (fresh) {
            if (const BaselinePlaylist *playlist = record.findPlaylist(id)) {
                it->second.insert(playlist->members.begin(), playlist->members.end());
            }
        }
        return it->second.contains(pathKey);
    };
    for (auto it = record.declined.begin(); it != record.declined.end();) {
        const std::string &key = it->first;
        bool keep = true;
        if (const auto renamed = renamedHereId(key)) {
            const BaselinePlaylist *playlist = record.findPlaylist(*renamed);
            const auto note = renamedHere(record, *renamed);
            keep = playlist && (!note || placeOf(record, *playlist) != note->was);
        } else if (const auto reordered = reorderedHereId(key)) {
            const BaselinePlaylist *playlist = record.findPlaylist(*reordered);
            keep = playlist && !playlist->folder;  // its order may still have to be taken (#571)
        } else if (key.starts_with(SeabassHead)) {
            const auto item = parseItemKey(key.substr(std::string_view(SeabassHead).size()));
            if (item && item->kind == ItemKey::Kind::Track) {
                keep = record.findTrack(item->pathKey) != nullptr;
            } else if (item && item->kind == ItemKey::Kind::Playlist) {
                keep = record.findPlaylist(item->playlistId) != nullptr;
            } else if (item && item->kind == ItemKey::Kind::Member) {
                keep = hasMember(item->playlistId, item->pathKey);
            } else if (item && !item->pathKey.empty()) {
                keep = record.findTrack(item->pathKey) != nullptr;  // a cue's mark (#560)
            }
        } else if (key.starts_with(UnknownHead)) {
            const auto item = parseItemKey(key.substr(std::string_view(UnknownHead).size()));
            if (item && item->kind == ItemKey::Kind::Track) {
                keep = record.findTrack(item->pathKey) != nullptr;
            } else if (item && item->kind == ItemKey::Kind::Playlist) {
                UnknownOfPlaylist unknown = parseUnknownOfPlaylist(it->second);
                std::erase_if(unknown.entries,
                              [&](const std::string &entry) { return !hasMember(item->playlistId, entry); });
                keep = record.findPlaylist(item->playlistId) != nullptr && !unknown.empty();
                if (keep) {
                    it->second = unknownOfPlaylistText(unknown);
                }
            }
        }
        it = keep ? std::next(it) : record.declined.erase(it);
    }
}

// rekeyed's part for one origin entry (#559) or one mark of something left
// open (#570), which each key of several gets: the item it names, under the
// key its track has now. A key that is now several gives each of them a
// track's or an entry's origin, as which of them Seabass added is not
// known and either way the planner asks; a cue's mark, which would tick a
// write, goes. The keys an unknown list names go the same way.
void rekeyOrigin(std::map<std::string, std::string> &out, const std::string &text, const std::string &state,
                 const std::function<std::string(const std::string &)> &keyNow,
                 const std::map<std::string, std::set<std::string>> &keysNow)
{
    const auto keysOf = [&](const std::string &key) {
        if (std::string now = keyNow(key); !now.empty()) {
            return std::vector<std::string>{std::move(now)};
        }
        const auto it = keysNow.find(key);
        return it == keysNow.end() ? std::vector<std::string>{}
                                   : std::vector<std::string>(it->second.begin(), it->second.end());
    };
    const std::string_view head = text.starts_with(SeabassHead) ? SeabassHead
        : text.starts_with(OpenHead)                            ? OpenHead
                                                                : UnknownHead;
    auto item = parseItemKey(text.substr(head.size()));
    if (item && head == UnknownHead && item->kind == ItemKey::Kind::Playlist) {
        UnknownOfPlaylist unknown = parseUnknownOfPlaylist(state);
        std::vector<std::string> entries;
        for (const std::string &entry : unknown.entries) {
            for (std::string &own : keysOf(entry)) {
                if (std::find(entries.begin(), entries.end(), own) == entries.end()) {
                    entries.push_back(std::move(own));
                }
            }
        }
        unknown.entries = std::move(entries);
        out.emplace(text, unknownOfPlaylistText(unknown));
        return;
    }
    if (const auto id = reorderedHereId(text)) {
        // The order rekordbox had (#571), of the keys its tracks have now.
        RekordboxBaseline one;
        one.declined.emplace(text, state);
        if (auto note = reorderedHere(one, *id)) {
            std::vector<std::string> was;
            for (const std::string &entry : note->was) {
                for (std::string &own : keysOf(entry)) {
                    was.push_back(std::move(own));
                }
            }
            note->was = std::move(was);
            writeReorderedHere(one, *id, *note);
            out.emplace(text, one.declined.at(text));
            return;
        }
    }
    if (!item || item->pathKey.empty()) {
        out.emplace(text, state);
        return;
    }
    const std::vector<std::string> keys = keysOf(item->pathKey);
    if (keys.size() > 1 && head != OpenHead && !structureKind(item->kind)) {
        return;
    }
    for (const std::string &own : keys) {
        item->pathKey = own;
        out.emplace(std::string(head) + itemKey(*item), state);
    }
}

}  // namespace

std::string seabassMarkKey(const std::string &itemKey)
{
    return std::string(SeabassHead) + itemKey;
}

bool isItemOriginKey(const std::string &key)
{
    return key.starts_with(SeabassHead) || key.starts_with(UnknownHead);
}

std::string leftOpenKey(const std::string &itemKey)
{
    return std::string(OpenHead) + itemKey;
}

std::optional<std::string> leftOpenItem(const std::string &key)
{
    if (!key.starts_with(OpenHead)) {
        return std::nullopt;
    }
    return key.substr(OpenHead.size());
}

bool isLeftOpen(const RekordboxBaseline &record, const std::string &itemKey)
{
    return record.declined.contains(leftOpenKey(itemKey));
}

void markLeftOpen(RekordboxBaseline &record, const std::string &itemKey)
{
    record.declined[leftOpenKey(itemKey)] = LeftOpenMark;
}

void settleLeftOpen(RekordboxBaseline &next, const RekordboxBaseline *previous, const std::set<std::string> &asked,
                    const std::set<std::string> &applied, const std::map<std::string, std::string> &declined,
                    const std::vector<std::string> &settled)
{
    std::set<std::string> open = asked;
    if (previous) {
        for (const auto &entry : previous->declined) {
            if (auto item = leftOpenItem(entry.first)) {
                open.insert(std::move(*item));
            }
        }
    }
    for (const auto &key : settled) {
        open.erase(key);
    }
    std::erase_if(next.declined, [](const auto &entry) { return leftOpenItem(entry.first).has_value(); });
    for (const auto &key : open) {
        if (!applied.contains(key) && !declined.contains(key)) {
            markLeftOpen(next, key);
        }
    }
}

const ItemOrigins::Line &ItemOrigins::lineOf(std::uint32_t playlistId) const
{
    const auto [it, fresh] = m_lines.try_emplace(playlistId);
    if (fresh) {
        if (const auto line = m_record.declined.find(unknownPlaylistKey(playlistId)); line != m_record.declined.end()) {
            UnknownOfPlaylist unknown = parseUnknownOfPlaylist(line->second);
            it->second.playlist = unknown.playlist;
            it->second.entries.insert(std::make_move_iterator(unknown.entries.begin()),
                                      std::make_move_iterator(unknown.entries.end()));
        }
    }
    return it->second;
}

ItemOrigin ItemOrigins::of(const std::string &itemKey) const
{
    const auto item = parseItemKey(itemKey);
    if (!item || !structureKind(item->kind)) {
        return ItemOrigin::Rekordbox;
    }
    if (m_record.declined.contains(seabassMarkKey(itemKey))) {
        return ItemOrigin::Seabass;
    }
    if (item->kind == ItemKey::Kind::Track) {
        return m_record.declined.contains(unknownTrackKey(item->pathKey)) ? ItemOrigin::Unknown : ItemOrigin::Rekordbox;
    }
    const Line &line = lineOf(item->playlistId);
    const bool listed = item->kind == ItemKey::Kind::Playlist ? line.playlist : line.entries.contains(item->pathKey);
    return listed ? ItemOrigin::Unknown : ItemOrigin::Rekordbox;
}

ItemOrigin itemOrigin(const RekordboxBaseline &record, const std::string &itemKey)
{
    return ItemOrigins(record).of(itemKey);
}

void setItemOrigin(RekordboxBaseline &record, const std::string &itemKey, ItemOrigin origin)
{
    setItemOrigins(record, {{itemKey, origin}});
}

void setItemOrigins(RekordboxBaseline &record, const std::vector<std::pair<std::string, ItemOrigin>> &origins)
{
    struct Line
    {
        UnknownOfPlaylist unknown;
        std::unordered_set<std::string> listed;
    };
    std::map<std::uint32_t, Line> lines;  // each playlist's, read once
    const auto lineOf = [&](std::uint32_t id) -> Line & {
        const auto [it, fresh] = lines.try_emplace(id);
        if (fresh) {
            if (const auto line = record.declined.find(unknownPlaylistKey(id)); line != record.declined.end()) {
                it->second.unknown = parseUnknownOfPlaylist(line->second);
                it->second.listed.insert(it->second.unknown.entries.begin(), it->second.unknown.entries.end());
            }
        }
        return it->second;
    };
    for (const auto &[itemKey, origin] : origins) {
        const auto item = parseItemKey(itemKey);
        if (!item || !structureKind(item->kind)) {
            continue;
        }
        record.declined.erase(seabassMarkKey(itemKey));
        if (item->kind == ItemKey::Kind::Track) {
            record.declined.erase(unknownTrackKey(item->pathKey));
            if (origin == ItemOrigin::Unknown) {
                record.declined[unknownTrackKey(item->pathKey)] = std::string(UnknownTrackMark);
            }
        } else {
            Line &line = lineOf(item->playlistId);
            if (item->kind == ItemKey::Kind::Playlist) {
                line.unknown.playlist = origin == ItemOrigin::Unknown;
            } else if (origin == ItemOrigin::Unknown) {
                if (line.listed.insert(item->pathKey).second) {
                    line.unknown.entries.push_back(item->pathKey);
                }
            } else {
                line.listed.erase(item->pathKey);
            }
        }
        if (origin == ItemOrigin::Seabass) {
            record.declined[seabassMarkKey(itemKey)] = SeabassAddedMark;
        }
    }
    for (auto &[id, line] : lines) {
        // Each listed entry once, where it was first written.
        std::unordered_set<std::string> written;
        std::erase_if(line.unknown.entries, [&](const std::string &entry) {
            return !line.listed.contains(entry) || !written.insert(entry).second;
        });
        const std::string lineKey = unknownPlaylistKey(id);
        if (line.unknown.empty()) {
            record.declined.erase(lineKey);
        } else {
            record.declined[lineKey] = unknownOfPlaylistText(line.unknown);
        }
    }
}

namespace
{

constexpr std::string_view ReplacedHead = "replaced";

bool isCueKind(ItemKey::Kind kind)
{
    return kind == ItemKey::Kind::HotCue || kind == ItemKey::Kind::MemoryCue || kind == ItemKey::Kind::MemoryLoop;
}

std::optional<std::int64_t> wholeMsOf(std::string_view text)
{
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc() || end != text.data() + text.size() || text.empty()) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::vector<CuePoint>> parseReplacedCues(const ItemKey &key, std::string_view text)
{
    if (!text.starts_with(ReplacedHead)) {
        return std::nullopt;
    }
    text.remove_prefix(ReplacedHead.size());
    std::vector<CuePoint> cues;
    while (!text.empty()) {
        if (text.front() != ' ') {
            return std::nullopt;
        }
        text.remove_prefix(1);
        const std::size_t end = text.find(' ');
        const std::string_view field = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end);
        const std::size_t dash = field.find('-', 1);
        const auto position = wholeMsOf(field.substr(0, dash));
        if (!position) {
            return std::nullopt;
        }
        CuePoint cue;
        if (key.kind == ItemKey::Kind::HotCue) {
            cue.kind = CuePoint::Kind::Hot;
            cue.hotCueNumber = key.pad;
        }
        cue.positionMs = static_cast<double>(*position);
        if (dash != std::string_view::npos) {
            const auto loopEnd = wholeMsOf(field.substr(dash + 1));
            if (!loopEnd) {
                return std::nullopt;
            }
            cue.isLoop = true;
            cue.loopEndMs = static_cast<double>(*loopEnd);
        }
        cues.push_back(cue);
    }
    if (cues.empty()) {
        return std::nullopt;
    }
    return cues;
}

// The same cues as a write and a read give them: places within a
// millisecond, pads aside (the caller compares one pad).
bool sameWrittenCues(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    std::vector<bool> used(b.size(), false);
    for (const CuePoint &cue : a) {
        bool found = false;
        for (std::size_t i = 0; i < b.size() && !found; ++i) {
            if (!used[i] && sameCuePlace(cue, b[i], 1.0)) {
                used[i] = found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// recordSeabassWrites' part for one track's cues (#560): each pad whose
// cues the write changed, and each memory cue or loop it took out, marked
// with what rekordbox had there, unless a mark already says it; a mark
// whose cues the write puts back goes.
void noteReplacedCues(RekordboxBaseline &record, const std::string &pathKey, const std::vector<BaselineCue> &before,
                      const std::vector<CuePoint> &after)
{
    std::map<int, std::vector<CuePoint>> wasOnPad;
    std::map<int, std::vector<CuePoint>> nowOnPad;
    std::vector<CuePoint> wasMemory;
    std::vector<CuePoint> nowMemory;
    for (const BaselineCue &cue : before) {
        if (cue.cue.kind == CuePoint::Kind::Hot) {
            wasOnPad[cue.cue.hotCueNumber].push_back(cue.cue);
        } else {
            wasMemory.push_back(cue.cue);
        }
    }
    for (const CuePoint &cue : after) {
        if (cue.kind == CuePoint::Kind::Hot) {
            nowOnPad[cue.hotCueNumber].push_back(cue);
        } else {
            nowMemory.push_back(cue);
        }
    }
    std::set<int> pads;
    for (const auto *map : {&wasOnPad, &nowOnPad}) {
        for (const auto &[pad, _] : *map) {
            pads.insert(pad);
        }
    }
    for (const int pad : pads) {
        const std::vector<CuePoint> &was = wasOnPad[pad];
        const std::vector<CuePoint> &now = nowOnPad[pad];
        if (sameWrittenCues(was, now)) {
            continue;
        }
        CuePoint padCue;
        padCue.kind = CuePoint::Kind::Hot;
        padCue.hotCueNumber = pad;
        const std::string key = cueItemKey(pathKey, padCue);
        if (const auto replaced = replacedCues(record, key)) {
            if (sameWrittenCues(*replaced, now)) {
                record.declined.erase(seabassMarkKey(key));
            }
            continue;
        }
        if (!was.empty()) {
            record.declined[seabassMarkKey(key)] = replacedCuesText(was);
        }
    }
    for (const CuePoint &cue : wasMemory) {
        const bool kept = std::any_of(nowMemory.begin(), nowMemory.end(),
                                      [&](const CuePoint &now) { return sameCuePlace(now, cue, 1.0); });
        const std::string mark = seabassMarkKey(cueItemKey(pathKey, cue));
        if (!kept && !record.declined.contains(mark)) {
            record.declined[mark] = replacedCuesText({cue});
        }
    }
    for (const CuePoint &now : nowMemory) {
        for (const CuePoint &cue : replacedMemoryCues(record, pathKey)) {
            if (sameCuePlace(now, cue, 1.0)) {
                record.declined.erase(seabassMarkKey(cueItemKey(pathKey, cue)));
            }
        }
    }
}

// recordSeabassWrites' part for a write that moved a track's cues with its
// grid (SeabassWrite::cuesMoved, #586): which of them nobody had decided
// about, as rekordbox's was not the recorded one.
struct MovedCues
{
    std::vector<bool> undecided;          // by the write's cues
    std::vector<CuePoint> recordedStays;  // the record's, at their old places
};

MovedCues undecidedOfMove(const std::vector<BaselineCue> &recorded, const std::vector<CuePoint> &before)
{
    std::map<int, std::vector<CuePoint>> recordedPad;
    std::map<int, std::vector<CuePoint>> pad;
    std::vector<CuePoint> recordedMemory;
    for (const BaselineCue &cue : recorded) {
        if (cue.cue.kind == CuePoint::Kind::Hot) {
            recordedPad[cue.cue.hotCueNumber].push_back(cue.cue);
        } else {
            recordedMemory.push_back(cue.cue);
        }
    }
    std::vector<CuePoint> memory;
    for (const CuePoint &cue : before) {
        if (cue.kind == CuePoint::Kind::Hot) {
            pad[cue.hotCueNumber].push_back(cue);
        } else {
            memory.push_back(cue);
        }
    }
    const auto in = [](const std::vector<CuePoint> &list, const CuePoint &cue) {
        return std::any_of(list.begin(), list.end(), [&](const CuePoint &other) { return sameCuePlace(other, cue, 1.0); });
    };
    MovedCues out;
    for (const CuePoint &cue : before) {
        out.undecided.push_back(cue.kind == CuePoint::Kind::Hot
                                    ? !sameWrittenCues(recordedPad[cue.hotCueNumber], pad[cue.hotCueNumber])
                                    : !in(recordedMemory, cue));
    }
    for (const BaselineCue &cue : recorded) {
        if (cue.cue.kind == CuePoint::Kind::Hot
                ? !sameWrittenCues(recordedPad[cue.cue.hotCueNumber], pad[cue.cue.hotCueNumber])
                : !in(memory, cue.cue)) {
            out.recordedStays.push_back(cue.cue);
        }
    }
    return out;
}

// A recorded cue that stays recorded, moved as Engine's one was: else it
// would read as changed in Engine too. Engine has none near it (the DJ set
// that pad elsewhere, or cleared it): as rekordbox's on the pad was, else
// as its nearest one was.
CuePoint movedWithTheGrid(CuePoint cue, const std::vector<std::pair<CuePoint, CuePoint>> &engineMoved,
                          const std::vector<std::pair<CuePoint, CuePoint>> &rekordboxMoved, double toleranceMs)
{
    using Move = std::pair<CuePoint, CuePoint>;
    const auto onItsPad = [&](const Move &move) {
        return cue.kind != CuePoint::Kind::Hot
            || (move.first.kind == CuePoint::Kind::Hot && move.first.hotCueNumber == cue.hotCueNumber);
    };
    const auto nearestOf = [&](const std::vector<Move> &moves, const auto &counts) {
        const Move *nearest = nullptr;
        for (const Move &move : moves) {
            if (counts(move)
                && (!nearest
                    || std::abs(move.first.positionMs - cue.positionMs)
                        < std::abs(nearest->first.positionMs - cue.positionMs))) {
                nearest = &move;
            }
        }
        return nearest;
    };
    const Move *move = nearestOf(engineMoved, [&](const Move &m) {
        return onItsPad(m) && sameCuePlace(m.first, cue, toleranceMs);
    });
    if (!move) {
        move = nearestOf(rekordboxMoved, onItsPad);
    }
    if (!move) {
        move = nearestOf(rekordboxMoved, [](const Move &) { return true; });
    }
    if (move) {
        const double by = move->second.positionMs - move->first.positionMs;
        cue.positionMs = std::max(0.0, cue.positionMs + by);
        if (cue.isLoop) {
            cue.loopEndMs += move->first.isLoop ? move->second.loopEndMs - move->first.loopEndMs : by;
        }
    }
    return cue;
}

// A "no" to a cue of rekordbox's holds for its state, which names its place
// (and a memory cue's key does too): the ones that held before the cues
// moved are written anew for where each is now. `recorded` are the record's
// cues that stay, from and to: the key of a memory cue rekordbox took out.
void moveAnswers(RekordboxBaseline &record, const std::string &pathKey, const std::vector<CuePoint> &before,
                 const std::vector<CuePoint> &after, const std::vector<std::pair<CuePoint, CuePoint>> &recorded)
{
    std::map<std::string, std::string> moved;
    std::set<std::string> gone;
    const auto move = [&](const std::string &key, const std::string &state, const std::string &keyNow,
                          const std::string &stateNow) {
        const auto answer = record.declined.find(key);
        if (answer == record.declined.end()) {
            return;
        }
        const std::string held = engineUpdateStateHash(state);
        const std::string holds = engineUpdateStateHash(stateNow);
        if (answer->second == held || answer->second == declinedForEither(held)) {
            gone.insert(key);
            moved[keyNow] = answer->second == held ? holds : declinedForEither(holds);
        }
    };
    const auto stored = [](CuePoint cue) {
        cue.positionMs = storedCueMs(cue.positionMs);
        cue.loopEndMs = cue.isLoop ? storedCueMs(cue.loopEndMs) : cue.loopEndMs;
        return cue;
    };
    std::map<int, std::pair<std::vector<CuePoint>, std::vector<CuePoint>>> pads;
    for (std::size_t i = 0; i < before.size(); ++i) {
        const CuePoint now = stored(after[i]);
        if (before[i].kind == CuePoint::Kind::Hot) {
            auto &[were, are] = pads[before[i].hotCueNumber];
            were.push_back(before[i]);
            are.push_back(now);
        } else {
            move(cueItemKey(pathKey, before[i]), cueMemoryState(&before[i]), cueItemKey(pathKey, now),
                 cueMemoryState(&now));
        }
    }
    for (const auto &[pad, cues] : pads) {
        const std::string key = cueItemKey(pathKey, cues.first.front());
        move(key, cuePadState(pad, withoutJunkCues(cues.first)), key, cuePadState(pad, withoutJunkCues(cues.second)));
    }
    for (const auto &[from, to] : recorded) {
        if (from.kind != CuePoint::Kind::Hot) {
            move(cueItemKey(pathKey, from), cueMemoryState(nullptr), cueItemKey(pathKey, to), cueMemoryState(nullptr));
        }
    }
    for (const std::string &key : gone) {
        record.declined.erase(key);
    }
    for (auto &[key, state] : moved) {
        record.declined[key] = std::move(state);
    }
}

// What the marks say rekordbox had, moved with its cues where rekordbox has
// it again and nobody decided about it.
void moveReplacedMarks(RekordboxBaseline &record, const std::string &pathKey, const std::vector<CuePoint> &before,
                       const std::vector<CuePoint> &after, const std::vector<bool> &undecided)
{
    std::map<std::string, std::string> moved;
    std::set<std::string> gone;
    for (std::size_t i = 0; i < before.size(); ++i) {
        const std::string mark = seabassMarkKey(cueItemKey(pathKey, before[i]));
        const auto replaced = undecided[i] ? replacedCues(record, cueItemKey(pathKey, before[i])) : std::nullopt;
        if (!replaced || gone.contains(mark)) {
            continue;
        }
        std::vector<CuePoint> was{before[i]};
        std::vector<CuePoint> now{after[i]};
        for (std::size_t j = i + 1; j < before.size() && before[i].kind == CuePoint::Kind::Hot; ++j) {
            if (before[j].kind == CuePoint::Kind::Hot && before[j].hotCueNumber == before[i].hotCueNumber) {
                was.push_back(before[j]);
                now.push_back(after[j]);
            }
        }
        if (sameWrittenCues(*replaced, was)) {
            gone.insert(mark);
            moved[seabassMarkKey(cueItemKey(pathKey, after[i]))] = replacedCuesText(now);
        }
    }
    for (const std::string &mark : gone) {
        record.declined.erase(mark);
    }
    for (auto &[mark, text] : moved) {
        record.declined[mark] = std::move(text);
    }
}

}  // namespace

std::string replacedCuesText(const std::vector<CuePoint> &cues)
{
    std::string out(ReplacedHead);
    for (const CuePoint &cue : cues) {
        out += ' ';
        out += std::to_string(std::llround(cue.positionMs));
        if (cue.isLoop) {
            out += '-';
            out += std::to_string(std::llround(cue.loopEndMs));
        }
    }
    return out;
}

std::optional<std::vector<CuePoint>> replacedCues(const RekordboxBaseline &record, const std::string &cueItemKeyText)
{
    const auto item = parseItemKey(cueItemKeyText);
    if (!item || !isCueKind(item->kind)) {
        return std::nullopt;
    }
    const auto mark = record.declined.find(seabassMarkKey(cueItemKeyText));
    if (mark == record.declined.end()) {
        return std::nullopt;
    }
    return parseReplacedCues(*item, mark->second);
}

std::vector<CuePoint> replacedMemoryCues(const RekordboxBaseline &record, const std::string &pathKey)
{
    std::vector<CuePoint> out;
    const std::string head = std::string(SeabassHead) + "cue:";
    for (auto it = record.declined.lower_bound(head); it != record.declined.end() && it->first.starts_with(head);
         ++it) {
        const auto item = parseItemKey(it->first.substr(SeabassHead.size()));
        if (!item || item->pathKey != pathKey
            || (item->kind != ItemKey::Kind::MemoryCue && item->kind != ItemKey::Kind::MemoryLoop)) {
            continue;
        }
        if (const auto cues = parseReplacedCues(*item, it->second)) {
            out.insert(out.end(), cues->begin(), cues->end());
        }
    }
    return out;
}

void settleItemOrigins(RekordboxBaseline &next, const RekordboxBaseline *previous,
                       const std::set<std::string> &applied, const std::set<std::string> &offered,
                       const std::map<std::string, std::set<std::string>> *engineMembers)
{
    const bool previousKnows = knowsOrigins(previous);
    // The origin keys this build settles: a track's, a playlist's, an
    // entry's and the unknown lists, and the cue marks carried below. Any
    // other key under the heads is a newer build's: it goes on as it was
    // (1.0 port review), from `next` or else from `previous`. Not the notes of
    // a rename and an order (#562, #571), which nextBaseline settled.
    const auto settledHere = [](const std::string &text) {
        if (!isItemOriginKey(text)) {
            return false;
        }
        const bool seabass = text.starts_with(SeabassHead);
        const auto item = parseItemKey(text.substr(seabass ? SeabassHead.size() : UnknownHead.size()));
        return item && (structureKind(item->kind) || (seabass && isCueKind(item->kind)));
    };
    std::erase_if(next.declined, [&](const auto &entry) { return settledHere(entry.first); });
    if (previous) {
        for (const auto &[text, state] : previous->declined) {
            if (isItemOriginKey(text) && !settledHere(text) && !isNoteOfBefore(text)) {
                next.declined.emplace(text, state);
            }
        }
    }
    // Seabass's cue marks (#560) go on, but not for a cue whose row the
    // save applied: the DJ took a side there, and what the save writes over
    // is marked anew (recordSeabassWrites).
    if (previous) {
        const std::string head = std::string(SeabassHead) + "cue:";
        for (auto it = previous->declined.lower_bound(head);
             it != previous->declined.end() && it->first.starts_with(head); ++it) {
            const std::string cueKey = it->first.substr(SeabassHead.size());
            const auto item = parseItemKey(cueKey);
            if (item && isCueKind(item->kind) && !applied.contains(cueKey) && next.findTrack(item->pathKey)) {
                next.declined.emplace(it->first, it->second);
            }
        }
    }
    const auto markOf = [&](const std::string &key) {
        return previous && previous->declined.contains(seabassMarkKey(key));
    };
    const auto byMaker = [](BaselineTrack::Maker maker) {
        return maker == BaselineTrack::Maker::Rekordbox ? ItemOrigin::Rekordbox
            : maker == BaselineTrack::Maker::Seabass    ? ItemOrigin::Seabass
                                                        : ItemOrigin::Unknown;
    };

    std::map<std::string, BaselineTrack::Maker> makers;  // a key's rows' one maker, Mixed where they disagree
    for (const auto &row : next.tracks) {
        const auto [it, first] = makers.emplace(row.pathKey, row.maker);
        if (!first && it->second != row.maker) {
            it->second = BaselineTrack::Maker::Mixed;
        }
    }
    for (const auto &[pathKey, maker] : makers) {
        const std::string key = trackItemKey(pathKey);
        ItemOrigin origin = byMaker(maker);
        // Seabass's or mixed ids say more than a record's "rekordbox": a
        // Seabass save put the row back after an export dropped it.
        const bool idsSay = maker == BaselineTrack::Maker::Seabass || maker == BaselineTrack::Maker::Mixed;
        if (previous && previous->findTrack(pathKey)) {
            if (markOf(key)) {
                origin = ItemOrigin::Seabass;
            } else if (idsSay) {
                // by the ids
            } else if (previous->declined.contains(unknownTrackKey(pathKey))) {
                origin = ItemOrigin::Unknown;
            } else if (previousKnows) {
                origin = ItemOrigin::Rekordbox;
            }
        }
        if (origin == ItemOrigin::Seabass) {
            next.declined[seabassMarkKey(key)] = SeabassAddedMark;
        } else if (origin == ItemOrigin::Unknown) {
            next.declined[unknownTrackKey(pathKey)] = std::string(UnknownTrackMark);
        }
    }

    // Ids rekordbox gave to another playlist (#99): previous's of the id is
    // not the one `next` has.
    std::set<std::uint32_t> reusedIds;
    for (const auto &key : offered) {
        if (const auto reused = parseReusedPlaylistItemKey(key)) {
            reusedIds.insert(reused->id);
        }
    }
    for (const auto &playlist : next.playlists) {
        const bool reused = reusedIds.contains(playlist.id);
        const BaselinePlaylist *before = previous && !reused ? previous->findPlaylist(playlist.id) : nullptr;
        UnknownOfPlaylist recorded;
        if (before) {
            if (const auto line = previous->declined.find(unknownPlaylistKey(playlist.id));
                line != previous->declined.end()) {
                recorded = parseUnknownOfPlaylist(line->second);
            }
        }
        const std::set<std::string> recordedUnknown(recorded.entries.begin(), recorded.entries.end());
        const std::set<std::string> recordedMembers =
            before ? std::set<std::string>(before->members.begin(), before->members.end()) : std::set<std::string>();
        // This Sync's answer for the playlist can bring its entries too:
        // their rows carry the playlist's key. Created under an id the
        // record held another playlist at (#99), all of them; renamed, the
        // ones Engine lacked (#125's answer that renames and gives Engine
        // rekordbox's tracks). An entry both sides already had may be
        // Seabass's.
        const bool answered = applied.contains(playlistItemKey(playlist.id));
        const bool broughtWhole = reused && answered;
        const std::set<std::string> *engineHad = nullptr;
        if (answered && before && before->path != playlist.path && engineMembers) {
            static const std::set<std::string> none;
            const auto at = engineMembers->find(before->path);
            engineHad = at == engineMembers->end() ? &none : &at->second;
        }
        const auto brought = [&](const std::string &member) {
            return broughtWhole || (engineHad && !engineHad->contains(member));
        };
        const auto originOf = [&](const std::string &key, bool inPrevious, bool listedUnknown,
                                  const std::string &member = {}) {
            if (!inPrevious) {
                return applied.contains(key) || (!member.empty() && brought(member)) ? ItemOrigin::Rekordbox
                                                                                     : ItemOrigin::Unknown;
            }
            if (markOf(key)) {
                return ItemOrigin::Seabass;
            }
            return listedUnknown || !previousKnows ? ItemOrigin::Unknown : ItemOrigin::Rekordbox;
        };
        UnknownOfPlaylist unknown;
        const std::string key = playlistItemKey(playlist.id);
        switch (originOf(key, before != nullptr, recorded.playlist)) {
        case ItemOrigin::Seabass:
            next.declined[seabassMarkKey(key)] = SeabassAddedMark;
            break;
        case ItemOrigin::Unknown:
            unknown.playlist = true;
            break;
        case ItemOrigin::Rekordbox:
            break;
        }
        std::set<std::string> seen;
        for (const auto &member : playlist.members) {
            if (!seen.insert(member).second) {
                continue;
            }
            const std::string memberKey = memberItemKey(playlist.id, member);
            switch (originOf(memberKey, recordedMembers.contains(member), recordedUnknown.contains(member), member)) {
            case ItemOrigin::Seabass:
                next.declined[seabassMarkKey(memberKey)] = SeabassAddedMark;
                break;
            case ItemOrigin::Unknown:
                unknown.entries.push_back(member);
                break;
            case ItemOrigin::Rekordbox:
                break;
            }
        }
        if (!unknown.empty()) {
            next.declined[unknownPlaylistKey(playlist.id)] = unknownOfPlaylistText(unknown);
        }
    }
    next.marksOwnAdditions = true;
}

namespace
{

// Colour and comment do not decide a cue's identity (the rule everywhere
// in Seabass): two cues are the same when they sit at the same place. As
// rekordbox's files hold it: what Seabass wrote is recorded to the
// fraction Engine has, and read back in whole milliseconds (#549).
bool sameCue(const CuePoint &a, const CuePoint &b)
{
    return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber
        && storedCueMs(a.positionMs) == storedCueMs(b.positionMs) && a.isLoop == b.isLoop
        && (!a.isLoop || storedCueMs(a.loopEndMs) == storedCueMs(b.loopEndMs));
}

int keyOrder(ItemKey::Kind kind)
{
    switch (kind) {
    case ItemKey::Kind::Track:
        return 0;
    case ItemKey::Kind::Playlist:
        return 1;
    case ItemKey::Kind::Member:
        return 2;
    case ItemKey::Kind::Order:
        return 3;
    default:
        return 4;
    }
}

void keepTrack(RekordboxBaseline &next, const RekordboxBaseline *previous, const std::string &pathKey)
{
    const bool inNext = next.findTrack(pathKey) != nullptr;
    const bool inPrevious = previous && previous->findTrack(pathKey) != nullptr;
    // The track's cue marks (#560) go and come with it.
    const auto cueMarkOfTrack = [&](const std::string &text) {
        if (!text.starts_with(SeabassHead)) {
            return false;
        }
        const auto item = parseItemKey(text.substr(SeabassHead.size()));
        return item && isCueKind(item->kind) && item->pathKey == pathKey;
    };
    if (inNext && !inPrevious) {
        std::erase_if(next.tracks, [&](const BaselineTrack &t) { return t.pathKey == pathKey; });
        next.trackIndex.invalidate();
        std::erase_if(next.declined, [&](const auto &entry) { return cueMarkOfTrack(entry.first); });
    } else if (!inNext && inPrevious) {
        for (const std::size_t i : previous->trackRowsOf(pathKey)) {
            next.tracks.push_back(previous->tracks[i]);
        }
        next.trackIndex.invalidate();
        for (const auto &[text, state] : previous->declined) {
            if (cueMarkOfTrack(text)) {
                next.declined[text] = state;
            }
        }
    }
}

// The ids whose playlist in `previous` is another item than next's (#99):
// a reused-id key among `keys` while previous still has the playlist at
// the recorded path.
std::set<std::uint32_t> otherItemIds(const RekordboxBaseline *previous, const std::set<std::string> &keys)
{
    std::set<std::uint32_t> ids;
    for (const auto &text : keys) {
        if (const auto reused = parseReusedPlaylistItemKey(text)) {
            const BaselinePlaylist *recorded = previous ? previous->findPlaylist(reused->id) : nullptr;
            if (recorded && recorded->path == reused->recordedPath) {
                ids.insert(reused->id);
            }
        }
    }
    return ids;
}

// previous's playlist `id`, or nullptr where it has none or a reused-id
// key took it out of its view (`otherItem`, keepPreviousItems).
const BaselinePlaylist *recordedPlaylist(const RekordboxBaseline *previous, std::uint32_t id,
                                         const std::set<std::uint32_t> &otherItem)
{
    return previous && !otherItem.contains(id) ? previous->findPlaylist(id) : nullptr;
}

void keepPlaylist(RekordboxBaseline &next, const RekordboxBaseline *previous, std::uint32_t id,
                  const std::set<std::uint32_t> &otherItem)
{
    const BaselinePlaylist *before = recordedPlaylist(previous, id, otherItem);
    const auto it = std::find_if(next.playlists.begin(), next.playlists.end(), [&](const BaselinePlaylist &p) {
        return p.id == id;
    });
    if (it == next.playlists.end()) {
        if (before) {
            // With its tracks, or the next plan takes Engine's copy for one
            // that was changed there. Not those this save removed: tracks
            // are kept before playlists, so next has the others.
            BaselinePlaylist restored = *before;
            std::erase_if(restored.members, [&](const std::string &member) {
                return previous->findTrack(member) != nullptr && next.findTrack(member) == nullptr;
            });
            next.playlists.push_back(std::move(restored));
        }
        return;
    }
    if (!before) {
        next.playlists.erase(it);
        return;
    }
    if (it->folder != before->folder) {
        // next holds the id as an item of the other kind (#124): what it
        // holds is that item's, never previous's. previous's playlist is
        // put back whole, its members in its order.
        *it = *before;
        return;
    }
    it->path = before->path;
    it->parentId = before->parentId;
    it->folder = before->folder;
}

void keepMember(RekordboxBaseline &next, const RekordboxBaseline *previous, std::uint32_t id,
                const std::string &pathKey, const std::set<std::uint32_t> &otherItem)
{
    const auto it = std::find_if(next.playlists.begin(), next.playlists.end(), [&](const BaselinePlaylist &p) {
        return p.id == id;
    });
    if (it == next.playlists.end()) {
        return;  // no playlist to hold it
    }
    std::erase(it->members, pathKey);
    const BaselinePlaylist *before = recordedPlaylist(previous, id, otherItem);
    if (!before) {
        return;
    }
    for (std::size_t i = 0; i < before->members.size(); ++i) {
        if (before->members[i] == pathKey) {
            const std::size_t at = std::min(i, it->members.size());
            it->members.insert(it->members.begin() + static_cast<std::ptrdiff_t>(at), pathKey);
        }
    }
}

void keepOrder(RekordboxBaseline &next, const RekordboxBaseline *previous, std::uint32_t id,
               const std::set<std::uint32_t> &otherItem)
{
    const BaselinePlaylist *before = recordedPlaylist(previous, id, otherItem);
    const auto it = std::find_if(next.playlists.begin(), next.playlists.end(), [&](const BaselinePlaylist &p) {
        return p.id == id;
    });
    if (!before || it == next.playlists.end()) {
        return;  // no recorded order, or no playlist to hold one
    }
    std::set<std::string> seen;
    std::set<std::string> inNext;
    for (const auto &key : it->members) {
        inNext.insert(key);
    }
    std::vector<std::string> order;  // previous's, first entries, of members next has
    for (const auto &key : before->members) {
        if (inNext.contains(key) && seen.insert(key).second) {
            order.push_back(key);
        }
    }
    const std::set<std::string> recorded(order.begin(), order.end());
    seen.clear();
    std::size_t at = 0;
    for (auto &key : it->members) {
        if (recorded.contains(key) && seen.insert(key).second) {
            key = order[at++];
        }
    }
}

void keepValue(RekordboxBaseline &next, const RekordboxBaseline *previous, const ItemKey &key,
               const std::string &text)
{
    const BaselineTrack *before = previous ? previous->findTrack(key.pathKey) : nullptr;
    for (const std::size_t i : next.trackRowsOf(key.pathKey)) {
        BaselineTrack &row = next.tracks[i];
        switch (key.kind) {
        case ItemKey::Kind::Rating:
            row.rating = before ? before->rating : std::nullopt;
            row.ratingOrigin = before ? before->ratingOrigin : ValueOrigin::Unknown;
            break;
        case ItemKey::Kind::Comment:
            row.comment = before ? before->comment : std::string();
            break;
        default:
            std::erase_if(row.cues, [&](const BaselineCue &c) { return cueItemKey(key.pathKey, c.cue) == text; });
            if (before) {
                for (const auto &cue : before->cues) {
                    if (cueItemKey(key.pathKey, cue.cue) == text) {
                        row.cues.push_back(cue);
                    }
                }
            }
            break;
        }
    }
    // A cue's Seabass mark (#560) goes back with it: settleItemOrigins
    // dropped it for a cue the page applied, and the cue did not land.
    if (isCueKind(key.kind)) {
        const std::string mark = seabassMarkKey(text);
        if (previous && previous->declined.count(mark)) {
            next.declined[mark] = previous->declined.at(mark);
        } else {
            next.declined.erase(mark);
        }
    }
    // An answer remembered with the value (MetadataEdit::rememberAs, a
    // declined entry of the value's key) goes back with it: the value did
    // not land, so neither did the answer, and the item is asked again as
    // before (#440).
    if (previous && previous->declined.count(text)) {
        next.declined[text] = previous->declined.at(text);
    } else {
        next.declined.erase(text);
    }
}

}  // namespace

void dropSettledCueMarks(RekordboxBaseline &record, const std::vector<std::string> &cueKeys)
{
    for (const std::string &key : cueKeys) {
        record.declined.erase(seabassMarkKey(key));
    }
}

std::vector<std::string> recordSeabassWrites(RekordboxBaseline &baseline, const std::vector<SeabassWrite> &writes,
                                             const std::set<std::string> &cueKeysLeft)
{
    std::vector<std::string> unlisted;
    for (const auto &write : writes) {
        const std::vector<std::size_t> &rows = baseline.trackRowsOf(write.pathKey);
        const bool found = !rows.empty();
        // A cue still asked about or declined (cueKeysLeft) stays as the
        // record has it, with its mark: the write carried rekordbox's cue
        // there only because nobody chose yet.
        // And a cue the write left as rekordbox had it just before, where
        // that already differed from the record: an export's or the DJ's,
        // not the write's (cuesBefore).
        std::set<std::string> untouched;
        std::optional<MovedCues> moved;
        if (found && write.cues && write.cuesBefore && write.cuesMoved && write.cues->size() == write.cuesBefore->size()) {
            moved = undecidedOfMove(baseline.tracks[rows.front()].cues, *write.cuesBefore);
        } else if (found && write.cues && write.cuesBefore) {
            const auto at = [&](const std::vector<CuePoint> &list, const std::string &cueKey) {
                std::vector<CuePoint> out;
                std::copy_if(list.begin(), list.end(), std::back_inserter(out),
                             [&](const CuePoint &cue) { return cueItemKey(write.pathKey, cue) == cueKey; });
                return out;
            };
            std::vector<CuePoint> recorded;
            for (const BaselineCue &cue : baseline.tracks[rows.front()].cues) {
                recorded.push_back(cue.cue);
            }
            std::set<std::string> keys;
            for (const std::vector<CuePoint> *list : {&std::as_const(recorded), &*write.cuesBefore}) {
                for (const CuePoint &cue : *list) {
                    keys.insert(cueItemKey(write.pathKey, cue));
                }
            }
            for (const std::string &cueKey : keys) {
                const auto before = at(*write.cuesBefore, cueKey);
                if (!sameWrittenCues(before, at(recorded, cueKey)) && sameWrittenCues(at(*write.cues, cueKey), before)) {
                    untouched.insert(cueKey);
                }
            }
        }
        const auto left = [&](const CuePoint &cue) {
            const std::string cueKey = cueItemKey(write.pathKey, cue);
            return cueKeysLeft.contains(cueKey) || untouched.contains(cueKey)
                || (moved && std::any_of(moved->recordedStays.begin(), moved->recordedStays.end(), [&](const CuePoint &stays) {
                       return stays.kind == cue.kind
                           && (cue.kind != CuePoint::Kind::Hot || stays.hotCueNumber == cue.hotCueNumber)
                           && sameCuePlace(stays, cue, 1.0);
                   }));
        };
        std::vector<std::pair<CuePoint, CuePoint>> rekordboxMoved;
        for (std::size_t i = 0; moved && i < write.cues->size(); ++i) {
            rekordboxMoved.emplace_back((*write.cuesBefore)[i], (*write.cues)[i]);
        }
        const auto movedStaying = [&](const CuePoint &cue, double bpm) {
            return movedWithTheGrid(cue, write.engineMoved, rekordboxMoved, cueToleranceMsFor(bpm, bpm));
        };
        std::vector<CuePoint> written;
        if (moved) {
            for (std::size_t i = 0; i < write.cues->size(); ++i) {
                if (!moved->undecided[i] && !cueKeysLeft.contains(cueItemKey(write.pathKey, (*write.cuesBefore)[i]))) {
                    written.push_back((*write.cues)[i]);
                }
            }
            std::vector<std::pair<CuePoint, CuePoint>> staying;
            for (const CuePoint &cue : moved->recordedStays) {
                staying.emplace_back(cue, movedStaying(cue, baseline.tracks[rows.front()].bpm));
            }
            moveAnswers(baseline, write.pathKey, *write.cuesBefore, *write.cues, staying);
            moveReplacedMarks(baseline, write.pathKey, *write.cuesBefore, *write.cues, moved->undecided);
        } else if (write.cues) {
            std::copy_if(write.cues->begin(), write.cues->end(), std::back_inserter(written),
                         [&](const CuePoint &cue) { return !left(cue); });
        }
        if (found && write.cues) {
            std::vector<BaselineCue> before = baseline.tracks[rows.front()].cues;
            std::erase_if(before, [&](const BaselineCue &cue) { return left(cue.cue); });
            noteReplacedCues(baseline, write.pathKey, before, written);
        }
        for (const std::size_t i : rows) {
            BaselineTrack &row = baseline.tracks[i];
            if (write.cues) {
                std::vector<BaselineCue> was = std::move(row.cues);
                row.cues.clear();
                for (const auto &cue : was) {
                    if (left(cue.cue)) {
                        row.cues.push_back(cue);
                        if (moved) {
                            row.cues.back().cue = movedStaying(cue.cue, row.bpm);
                        }
                    }
                }
                for (const auto &cue : written) {
                    // A cue the write left as it was keeps who put it there.
                    const auto same = std::find_if(was.begin(), was.end(), [&](const BaselineCue &old) {
                        return old.cue.kind == cue.kind
                            && (cue.kind != CuePoint::Kind::Hot || old.cue.hotCueNumber == cue.hotCueNumber)
                            && sameCuePlace(old.cue, cue, 1.0) && old.cue.comment == cue.comment
                            && old.cue.color == cue.color;
                    });
                    row.cues.push_back(BaselineCue{cue, same == was.end() ? ValueOrigin::Seabass : same->origin});
                }
            }
            if (write.rating) {
                row.rating = *write.rating > 0 ? write.rating : std::nullopt;
                row.ratingOrigin = ValueOrigin::Seabass;
            }
            if (write.comment) {
                row.comment = *write.comment;
            }
        }
        if (found && write.comment) {
            baseline.declined[commentItemKey(write.pathKey)] = seabassCommentMarker(*write.comment);
        }
        if (found && write.genre) {
            baseline.declined[genreItemKey(write.pathKey)] = seabassGenreMarker(*write.genre);
        }
        if (!found) {
            unlisted.push_back(write.pathKey);
        }
    }
    return unlisted;
}

std::string seabassCommentMarker(const std::string &comment)
{
    std::uint64_t hash = 14695981039346656037ULL;  // FNV-1a 64: the same in every build
    for (const unsigned char c : comment) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    return std::string("written ") + text;
}

std::string genreItemKey(const std::string &pathKey)
{
    return "genre:" + pathKey;
}

std::string seabassGenreMarker(const std::string &genre)
{
    return seabassCommentMarker(genre);
}

void keepPreviousItems(RekordboxBaseline &next, const RekordboxBaseline *previous, const std::set<std::string> &keys)
{
    std::vector<std::pair<ItemKey, std::string>> parsed;
    const std::set<std::uint32_t> otherItem = otherItemIds(previous, keys);
    for (const auto &text : keys) {
        if (auto key = parseItemKey(text)) {
            parsed.emplace_back(std::move(*key), text);
        }
    }
    std::stable_sort(parsed.begin(), parsed.end(), [](const auto &a, const auto &b) {
        return keyOrder(a.first.kind) < keyOrder(b.first.kind);
    });
    // Who put an item there goes with it (#559): see after the loop.
    const auto present = [](const RekordboxBaseline &record, const ItemKey &key) {
        if (key.kind == ItemKey::Kind::Track) {
            return record.findTrack(key.pathKey) != nullptr;
        }
        const BaselinePlaylist *playlist = record.findPlaylist(key.playlistId);
        return playlist
            && (key.kind == ItemKey::Kind::Playlist
                || std::find(playlist->members.begin(), playlist->members.end(), key.pathKey)
                    != playlist->members.end());
    };
    std::vector<std::pair<std::string, bool>> wasThere;  // structure keys, and whether next had the item
    for (const auto &[key, text] : parsed) {
        if (structureKind(key.kind)) {
            wasThere.emplace_back(text, present(next, key));
        }
        // A playlist put back brings its entries along.
        const BaselinePlaylist *before =
            key.kind == ItemKey::Kind::Playlist ? recordedPlaylist(previous, key.playlistId, otherItem) : nullptr;
        const BaselinePlaylist *now = before ? next.findPlaylist(key.playlistId) : nullptr;
        if (before && (!now || now->folder != before->folder)) {
            for (const std::string &member : before->members) {
                wasThere.emplace_back(memberItemKey(key.playlistId, member), false);
            }
        }
    }
    for (const auto &[key, text] : parsed) {
        switch (key.kind) {
        case ItemKey::Kind::Track:
            keepTrack(next, previous, key.pathKey);
            break;
        case ItemKey::Kind::Playlist:
            keepPlaylist(next, previous, key.playlistId, otherItem);
            // Where the rename did not land, it is still to be asked (#562).
            if (const std::string note = renamedHereKey(key.playlistId);
                recordedPlaylist(previous, key.playlistId, otherItem) && previous->declined.contains(note)) {
                next.declined.emplace(note, previous->declined.at(note));
            }
            break;
        case ItemKey::Kind::Member:
            keepMember(next, previous, key.playlistId, key.pathKey, otherItem);
            break;
        case ItemKey::Kind::Order:
            keepOrder(next, previous, key.playlistId, otherItem);
            // Where rekordbox's order did not land, it is still to be asked
            // (#571).
            if (const std::string note = reorderedHereKey(key.playlistId);
                recordedPlaylist(previous, key.playlistId, otherItem) && previous->declined.contains(note)) {
                next.declined.emplace(note, previous->declined.at(note));
            }
            break;
        default:
            keepValue(next, previous, key, text);
            break;
        }
    }
    // An item put back has previous's origin, and one taken out none. Put
    // back into a record that keeps origins from one that did not, nothing
    // says who made it.
    std::optional<ItemOrigins> was;
    if (previous) {
        was.emplace(*previous);
    }
    std::vector<std::pair<std::string, ItemOrigin>> origins;
    for (const auto &[text, before] : wasThere) {
        const ItemKey key = *parseItemKey(text);
        const bool now = present(next, key);
        if (now == before) {
            continue;
        }
        ItemOrigin origin = ItemOrigin::Rekordbox;
        if (now) {
            origin = was ? was->of(text) : ItemOrigin::Unknown;
            if (origin == ItemOrigin::Rekordbox && next.marksOwnAdditions && !knowsOrigins(previous)) {
                origin = ItemOrigin::Unknown;
            }
        }
        origins.emplace_back(text, origin);
    }
    setItemOrigins(next, origins);
    pruneItemOrigins(next);
}

RekordboxBaseline nextBaseline(const RekordboxBaseline *previous, const std::vector<Track> &rekordboxNow,
                               const std::vector<PlaylistInfo> &playlists, std::uint64_t sequence,
                               const std::set<std::string> &offered, const std::set<std::string> &applied,
                               const std::map<std::string, std::string> &declined,
                               const std::function<std::string(const std::string &)> &stickRelativeOf,
                               const std::function<std::string(const std::string &)> &pathKeyOf, BaselineGaps *gaps,
                               bool tracksMissing)
{
    RekordboxBaseline next = baselineFrom(rekordboxNow, playlists, sequence, stickRelativeOf, pathKeyOf, gaps);
    RekordboxBaseline exported;  // the playlists as rekordbox has them
    exported.pdbSequence = next.pdbSequence;
    exported.playlists = next.playlists;
    if (previous) {
        // What Seabass renamed keeps its new name, and all that is in it is
        // recorded there, where Engine has it (#562).
        std::set<std::uint32_t> renamedBack;
        for (const auto &key : applied) {
            if (const auto item = parseItemKey(key); item && item->kind == ItemKey::Kind::Playlist) {
                renamedBack.insert(item->playlistId);
            }
        }
        nameAsHere(next, *previous, renamedBack);
        next.engineUuid = previous->engineUuid;
        for (auto &row : next.tracks) {
            const BaselineTrack *before = previous->findTrack(row.pathKey);
            if (!before) {
                continue;
            }
            if (row.rating == before->rating) {
                row.ratingOrigin = before->ratingOrigin;
            }
            for (auto &cue : row.cues) {
                const auto same = std::find_if(before->cues.begin(), before->cues.end(), [&](const BaselineCue &b) {
                    return sameCue(b.cue, cue.cue);
                });
                if (same != before->cues.end()) {
                    cue.origin = same->origin;
                }
            }
        }
    }

    // Cues that could not be read, here or in Engine, were not compared:
    // the record of them stays the previous one, never "no cues" (#263).
    for (const Track &track : rekordboxNow) {
        if (!track.cuesDamaged && !track.cueFileMissing) {
            continue;
        }
        const std::string key = pathKeyOf(stickRelativeOf(track.filePath));
        const BaselineTrack *before = previous ? previous->findTrack(key) : nullptr;
        if (!before && track.cuesDamaged) {
            std::erase_if(next.tracks, [&](const BaselineTrack &t) { return t.pathKey == key; });
            next.trackIndex.invalidate();
        }
        for (auto &row : next.tracks) {
            if (before && row.pathKey == key) {
                row.cues = before->cues;
            }
        }
    }

    std::set<std::string> kept;
    for (const auto &key : offered) {
        // A reused id's key reads `previous` for the others, whatever
        // became of its row.
        if (!applied.contains(key) || parseReusedPlaylistItemKey(key)) {
            kept.insert(key);
        }
    }
    for (const auto &[key, hash] : declined) {
        kept.insert(key);
    }
    if (previous && tracksMissing) {
        // Track entries were left out of this read (#508): any track the
        // record has and the list lacks may be one of them, so the record
        // keeps its row, its places and what was left out of a Sync about
        // it. One really gone from rekordbox is then offered for removal at
        // the next whole read, as nothing is while one is missing.
        std::set<std::string> listed;
        for (const auto &row : next.tracks) {
            listed.insert(row.pathKey);
        }
        std::set<std::string> missing;
        for (const auto &row : previous->tracks) {
            if (!listed.contains(row.pathKey)) {
                missing.insert(row.pathKey);
            }
        }
        for (const auto &key : missing) {
            kept.insert(trackItemKey(key));
        }
        for (const auto &playlist : previous->playlists) {
            for (const auto &member : playlist.members) {
                if (missing.contains(member)) {
                    kept.insert(memberItemKey(playlist.id, member));
                }
            }
        }
        const std::string genreHead = genreItemKey({});
        for (const auto &[key, hash] : previous->declined) {
            const auto parsed = parseItemKey(key);
            const std::string pathKey = parsed ? parsed->pathKey
                : key.rfind(genreHead, 0) == 0 ? key.substr(genreHead.size())
                                                : std::string();
            // Not only the record's tracks: a new one the DJ said no to
            // has its "no" here and no row.
            if (!pathKey.empty() && !listed.contains(pathKey)) {
                kept.insert(key);
            }
        }
    }
    // A comment that did not read was not compared (#508): the record
    // keeps the one it had, and its answer; a track it did not have is not
    // recorded as having none.
    for (const Track &track : rekordboxNow) {
        if (!track.commentUnread) {
            continue;
        }
        const std::string key = pathKeyOf(stickRelativeOf(track.filePath));
        if (previous && previous->findTrack(key)) {
            kept.insert(commentItemKey(key));
        } else {
            std::erase_if(next.tracks, [&](const BaselineTrack &t) { return t.pathKey == key; });
            next.trackIndex.invalidate();
        }
    }
    keepPreviousItems(next, previous, kept);

    // Never a reused id's key: the plan's own, outside the file's grammar.
    next.declined.clear();
    for (const auto &[key, hash] : declined) {
        if (!parseReusedPlaylistItemKey(key)) {
            next.declined.emplace(key, hash);
        }
    }
    if (previous) {
        // Not the declines of an old playlist whose id rekordbox gave to
        // another item: they were made about that playlist.
        const std::set<std::uint32_t> otherItem = otherItemIds(previous, kept);
        for (const auto &[key, hash] : previous->declined) {
            if (!kept.contains(key)) {
                continue;
            }
            if (const auto parsed = parseItemKey(key);
                parsed
                && (parsed->kind == ItemKey::Kind::Playlist || parsed->kind == ItemKey::Kind::Member
                    || parsed->kind == ItemKey::Kind::Order)
                && otherItem.contains(parsed->playlistId)) {
                continue;
            }
            next.declined.emplace(key, hash);  // a new decline of the same key wins
        }
    }
    carryRenameNotes(next, previous, exported);
    carryOrderNotes(next, previous, exported, applied);
    return next;
}

namespace
{

bool isBelow(const RekordboxBaseline &tree, const BaselinePlaylist &playlist, std::uint32_t folderId)
{
    std::set<std::uint32_t> seen;
    for (std::uint32_t at = playlist.parentId; at != 0 && seen.insert(at).second;) {
        if (at == folderId) {
            return true;
        }
        const BaselinePlaylist *parent = tree.findPlaylist(at);
        at = parent ? parent->parentId : 0;
    }
    return false;
}

std::vector<std::string> onlyThose(const std::vector<std::string> &keys, const std::set<std::string> &wanted)
{
    std::vector<std::string> out;
    for (const auto &key : firstOccurrences(keys)) {
        if (wanted.contains(key)) {
            out.push_back(key);
        }
    }
    return out;
}

// Which of `was` (the same keys as `now`, each once) a save moved to give
// `now`: those outside the heaviest order the two have in common. A key in
// `heavy` weighs more than all others together, so where a move can be told
// two ways (a swap) the one that moves the others is taken.
std::set<std::string> movedBetween(const std::vector<std::string> &was, const std::vector<std::string> &now,
                                   const std::set<std::string> &heavy)
{
    std::unordered_map<std::string, std::size_t> wasAt;
    for (std::size_t i = 0; i < was.size(); ++i) {
        wasAt[was[i]] = i;
    }
    const std::size_t n = now.size();
    const std::size_t heavyWeight = n + 1;
    // The heaviest increasing run of was-places along now, by a Fenwick tree of
    // (weight, end) over the was-places.
    std::vector<std::pair<std::size_t, std::size_t>> tree(n + 1, {0, n});
    std::vector<std::size_t> previous(n, n);
    std::pair<std::size_t, std::size_t> best{0, n};
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t place = wasAt.at(now[i]);
        std::pair<std::size_t, std::size_t> before{0, n};
        for (std::size_t at = place; at > 0; at -= at & (~at + 1)) {
            before = std::max(before, tree[at]);
        }
        previous[i] = before.second;
        const std::pair<std::size_t, std::size_t> here{before.first + (heavy.contains(now[i]) ? heavyWeight : 1), i};
        best = std::max(best, here);
        for (std::size_t at = place + 1; at <= n; at += at & (~at + 1)) {
            tree[at] = std::max(tree[at], here);
        }
    }
    std::set<std::string> moved(now.begin(), now.end());
    for (std::size_t i = best.second; i < n; i = previous[i]) {
        moved.erase(now[i]);
    }
    return moved;
}

// Whether `key` has in `theirs` the neighbour it has in `ours`: the one before
// it, or with none before it the one after it.
bool sameNeighbour(const std::string &key, const std::vector<std::string> &ours, const std::vector<std::string> &theirs)
{
    const auto mine = std::find(ours.begin(), ours.end(), key);
    const auto other = std::find(theirs.begin(), theirs.end(), key);
    if (mine == ours.end() || other == theirs.end()) {
        return false;
    }
    if (mine != ours.begin()) {
        return other != theirs.begin() && *std::prev(mine) == *std::prev(other);
    }
    if (std::next(mine) == ours.end()) {
        return true;  // alone, so nowhere to be wrong
    }
    return std::next(other) != theirs.end() && *std::next(mine) == *std::next(other);
}

class Agreement
{
public:
    Agreement(RekordboxBaseline &record, const RekordboxBaseline &before, const RekordboxBaseline &after,
              const EngineAfterSave &engine, const std::set<std::string> &held, const RekordboxBaseline &exported)
        : m_record(record)
        , m_exported(exported)
        , m_before(before)
        , m_after(after)
        , m_engine(engine)
        , m_held(held)
    {
    }

    AdoptedChanges run()
    {
        const auto origins = [&] {
            std::map<std::string, std::string> out;
            for (const auto &entry : m_record.declined) {
                if (isItemOriginKey(entry.first)) {
                    out.insert(entry);
                }
            }
            return out;
        };
        const auto originsBefore = origins();
        newTracks();
        playlistsMadeOrRenamed();
        playlistsGone();
        for (const auto &playlist : m_after.playlists) {
            if (!playlist.folder) {
                membersAndOrder(playlist);
            }
        }
        tracksGone();
        dropSettledAnswers();
        setItemOrigins(m_record, m_origins);
        m_result.originsChanged = origins() != originsBefore;
        return std::move(m_result);
    }

private:
    // An answer to an item the record, rekordbox and Engine now have alike:
    // kept, it would answer rekordbox's next change to the same value too.
    void dropSettledAnswers()
    {
        std::erase_if(m_record.declined, [&](const auto &answer) {
            const auto item = parseItemKey(answer.first);
            if (!item || m_held.contains(answer.first)) {
                return false;
            }
            if (item->kind == ItemKey::Kind::Rating || item->kind == ItemKey::Kind::Comment) {
                const BaselineTrack *mine = m_record.findTrack(item->pathKey);
                const BaselineTrack *row = m_after.findTrack(item->pathKey);
                const EngineAfterSave::Track *theirs = engineTrack(item->pathKey);
                if (!mine || !row || !theirs) {
                    return false;
                }
                return item->kind == ItemKey::Kind::Rating
                    ? effectiveRating(mine->rating) == effectiveRating(row->rating)
                        && effectiveRating(row->rating) == effectiveRating(theirs->rating)
                    : mine->comment == row->comment && row->comment == theirs->comment;
            }
            if (item->kind == ItemKey::Kind::Member) {
                const BaselinePlaylist *mine = m_record.findPlaylist(item->playlistId);
                const BaselinePlaylist *playlist = m_after.findPlaylist(item->playlistId);
                const EngineAfterSave::Node *node =
                    mine ? engineAt(mine->path, recordTitles(mine->parentId, titleOf(m_record, *mine))) : nullptr;
                if (!playlist || !node || twiceInEngine(item->pathKey)) {
                    return false;
                }
                const auto has = [&](const std::vector<std::string> &members) {
                    return std::find(members.begin(), members.end(), item->pathKey) != members.end();
                };
                return has(mine->members) == has(playlist->members) && has(playlist->members) == has(node->members);
            }
            return false;
        });
    }

    // Who put a playlist or an entry there (#559), written all at once when
    // the run ends: one setItemOrigin an entry reads and writes the
    // playlist's whole seabass-unknown line each time. Nothing in the run
    // reads them back.
    void origin(const std::string &key, ItemOrigin who) { m_origins.emplace_back(key, who); }

    void note(bool taken, const std::string &key)
    {
        if (taken) {
            ++m_result.taken;
            m_record.declined.erase(key);
            m_record.declined.erase(leftOpenKey(key));
        } else {
            m_result.left.push_back(key);
        }
    }

    // The save's own moves in rekordbox, when Engine has each of them where
    // rekordbox has it (by the same neighbour) though its order is another:
    // the player reordered it. The record takes only those moves, each to
    // after the nearest one before it in rekordbox that it has, or else
    // before the nearest one after it, so that what Engine changed stays
    // Engine's change and what rekordbox changed before stays rekordbox's.
    // Only over tracks that rekordbox before and after, the record and Engine
    // each have once.
    bool takeOwnMoves(BaselinePlaylist &mine, const BaselinePlaylist &was, const std::vector<std::string> &now,
                      const std::vector<std::string> &theirs, const std::set<std::string> &shared) const
    {
        std::set<std::string> keys;
        for (const auto &key : shared) {
            if (std::count(was.members.begin(), was.members.end(), key) == 1) {
                keys.insert(key);
            }
        }
        const std::vector<std::string> before = onlyThose(was.members, keys);
        const std::vector<std::string> after = onlyThose(now, keys);
        const std::vector<std::string> engine = onlyThose(theirs, keys);
        std::set<std::string> elsewhere;
        for (const auto &key : after) {
            if (!sameNeighbour(key, after, engine)) {
                elsewhere.insert(key);
            }
        }
        const std::set<std::string> moved = movedBetween(before, after, elsewhere);
        if (moved.empty() || std::any_of(moved.begin(), moved.end(), [&](const std::string &key) { return elsewhere.contains(key); })) {
            return false;
        }
        std::erase_if(mine.members, [&](const std::string &key) { return moved.contains(key); });
        for (std::size_t i = 0; i < after.size(); ++i) {
            if (!moved.contains(after[i])) {
                continue;
            }
            std::optional<std::ptrdiff_t> at;
            for (std::size_t j = i; j-- > 0 && !at;) {
                const auto found = std::find(mine.members.begin(), mine.members.end(), after[j]);
                if (found != mine.members.end()) {
                    at = found - mine.members.begin() + 1;
                }
            }
            for (std::size_t j = i + 1; j < after.size() && !at; ++j) {
                const auto found = std::find(mine.members.begin(), mine.members.end(), after[j]);
                if (found != mine.members.end()) {
                    at = found - mine.members.begin();
                }
            }
            mine.members.insert(mine.members.begin() + at.value_or(0), after[i]);
        }
        return true;
    }

    BaselinePlaylist *recorded(std::uint32_t id)
    {
        const auto it = std::find_if(m_record.playlists.begin(), m_record.playlists.end(),
                                     [&](const BaselinePlaylist &p) { return p.id == id; });
        return it == m_record.playlists.end() ? nullptr : &*it;
    }

    // Engine's one row of the file; nullptr for none, or for several.
    const EngineAfterSave::Track *engineTrack(const std::string &key) const
    {
        const auto it = m_engine.tracks.find(key);
        return it == m_engine.tracks.end() || it->second.rows != 1 ? nullptr : &it->second;
    }

    bool twiceInEngine(const std::string &key) const { return m_engine.tracks.contains(key) && !engineTrack(key); }

    // The titles down to this playlist, as the record has its folders.
    std::vector<std::string> recordTitles(std::uint32_t parentId, const std::string &title) const
    {
        std::vector<std::string> out{title};
        std::set<std::uint32_t> seen;
        while (parentId != 0 && seen.insert(parentId).second) {
            const BaselinePlaylist *parent = m_record.findPlaylist(parentId);
            if (!parent) {
                break;
            }
            out.insert(out.begin(), titleOf(m_record, *parent));
            parentId = parent->parentId;
        }
        return out;
    }

    // Engine's playlist at `path`; nullptr for none, for several, and for
    // another one whose titles spell the same path (#324).
    const EngineAfterSave::Node *engineAt(const std::string &path, const std::vector<std::string> &titles) const
    {
        const auto it = m_engine.playlists.find(path);
        if (it == m_engine.playlists.end() || it->second.count != 1
            || (!it->second.titles.empty() && it->second.titles != titles)) {
            return nullptr;
        }
        return &it->second;
    }

    // A playlist with playlists in it reads as a folder in Engine, with
    // tracks of its own or without (#361); an empty folder as an empty
    // playlist (#360).
    static bool isKind(const EngineAfterSave::Node &node, bool folder)
    {
        return folder ? node.folder || node.members.empty() : !node.folder || !node.members.empty();
    }

    // Both have exactly these tracks in this order, each of them clear.
    bool sameList(const BaselinePlaylist &rekordbox, const EngineAfterSave::Node &node) const
    {
        return rekordbox.members == node.members
            && std::none_of(node.members.begin(), node.members.end(),
                            [&](const std::string &key) { return twiceInEngine(key); });
    }

    void newTracks()
    {
        std::vector<const BaselineTrack *> made;  // added at the end: each add has the index built again
        for (const auto &row : m_after.tracks) {
            const BaselineTrack *was = m_before.findTrack(row.pathKey);
            const EngineAfterSave::Track *theirs = engineTrack(row.pathKey);
            if (!m_record.findTrack(row.pathKey)) {
                const bool settled =
                    theirs && ratingAndCommentSettled(row.rating, row.comment, theirs->rating, theirs->comment);
                if (settled) {
                    made.push_back(&row);
                }
                note(settled, trackItemKey(row.pathKey));
                continue;
            }
            putBackByIds(row.pathKey);
            const std::vector<std::size_t> rows = m_record.trackRowsOf(row.pathKey);
            for (const std::size_t i : rows) {
                BaselineTrack &mine = m_record.tracks[i];
                if (was && row.pdbId != was->pdbId && mine.pdbId == was->pdbId) {
                    mine.pdbId = row.pdbId;
                }
                if (was && row.analysisFile != was->analysisFile && mine.analysisFile == was->analysisFile) {
                    mine.analysisFile = row.analysisFile;
                }
            }
            if (!theirs || rows.size() != 1 || m_after.trackRowsOf(row.pathKey).size() != 1) {
                continue;
            }
            BaselineTrack &mine = m_record.tracks[rows.front()];
            const std::string rating = ratingItemKey(row.pathKey);
            if (!m_held.contains(rating) && effectiveRating(mine.rating) != effectiveRating(row.rating)
                && effectiveRating(row.rating) == effectiveRating(theirs->rating)) {
                mine.rating = row.rating;
                mine.ratingOrigin = row.ratingOrigin;
                note(true, rating);
            }
            const std::string comment = commentItemKey(row.pathKey);
            if (!m_held.contains(comment) && mine.comment != row.comment && row.comment == theirs->comment) {
                mine.comment = row.comment;
                note(true, comment);
            }
        }
        for (const BaselineTrack *row : made) {
            m_record.tracks.push_back(*row);
            setItemOrigin(m_record, trackItemKey(row->pathKey), makerOrigin(m_after, row->pathKey));
        }
        m_record.trackIndex.invalidate();
    }

    // The one maker of a track's rows by their master ids (#559): Mixed
    // where they disagree.
    static BaselineTrack::Maker makerOf(const RekordboxBaseline &side, const std::string &pathKey)
    {
        std::optional<BaselineTrack::Maker> maker;
        for (const std::size_t i : side.trackRowsOf(pathKey)) {
            if (maker && *maker != side.tracks[i].maker) {
                return BaselineTrack::Maker::Mixed;
            }
            maker = side.tracks[i].maker;
        }
        return maker.value_or(BaselineTrack::Maker::Unknown);
    }

    // Who made a track that comes into the record, by its rows' master ids
    // (#559): Unknown where they disagree or were not read.
    static ItemOrigin makerOrigin(const RekordboxBaseline &side, const std::string &pathKey)
    {
        const BaselineTrack::Maker maker = makerOf(side, pathKey);
        return maker == BaselineTrack::Maker::Rekordbox ? ItemOrigin::Rekordbox
            : maker == BaselineTrack::Maker::Seabass    ? ItemOrigin::Seabass
                                                        : ItemOrigin::Unknown;
    }

    // A track the record has whose rows now carry Seabass's ids, or mixed
    // ones (#559, review MUST 3): a Seabass save wrote the row, maybe after
    // an export dropped rekordbox's, so the record's "rekordbox" no longer
    // holds.
    void putBackByIds(const std::string &pathKey)
    {
        const std::string key = trackItemKey(pathKey);
        const BaselineTrack::Maker maker = makerOf(m_after, pathKey);
        if (maker == BaselineTrack::Maker::Seabass && itemOrigin(m_record, key) != ItemOrigin::Seabass) {
            setItemOrigin(m_record, key, ItemOrigin::Seabass);
        } else if (maker == BaselineTrack::Maker::Mixed && itemOrigin(m_record, key) == ItemOrigin::Rekordbox) {
            setItemOrigin(m_record, key, ItemOrigin::Unknown);
        }
    }

    // An item both libraries have now that the record takes (#559): the
    // save's own, Seabass's; one export.pdb had before the save may be
    // rekordbox's or an earlier Seabass's.
    void taken(const std::string &key, bool beforeHadIt)
    {
        origin(key, beforeHadIt ? ItemOrigin::Unknown : ItemOrigin::Seabass);
    }

    void tracksGone()
    {
        std::set<std::string> keys;
        for (const auto &row : m_record.tracks) {
            if (!m_after.findTrack(row.pathKey)) {
                keys.insert(row.pathKey);
            }
        }
        std::set<std::string> gone;
        for (const auto &key : keys) {
            const bool inNeither = !m_engine.tracks.contains(key);
            if (inNeither) {
                gone.insert(key);
            }
            note(inNeither, trackItemKey(key));
        }
        std::erase_if(m_record.tracks, [&](const BaselineTrack &t) { return gone.contains(t.pathKey); });
        m_record.trackIndex.invalidate();
        for (const auto &key : gone) {
            setItemOrigin(m_record, trackItemKey(key), ItemOrigin::Rekordbox);
        }
    }

    // Where the record puts a node with this parent and title.
    std::optional<std::string> recordPath(std::uint32_t parentId, const std::string &title)
    {
        if (parentId == 0) {
            return title;
        }
        const BaselinePlaylist *parent = recorded(parentId);
        return parent ? std::optional<std::string>(parent->path + "/" + title) : std::nullopt;
    }

    // Engine's playlist of the record is not at its path any more. Where
    // another of rekordbox's playlists has the path now, Engine's one there
    // is that one only if the save made it so in both or it holds the same
    // tracks: two names swapped in rekordbox alone look the same from here.
    bool leftItsPath(const BaselinePlaylist &mine, bool own) const
    {
        const auto there = m_engine.playlists.find(mine.path);
        if (there == m_engine.playlists.end()) {
            return true;
        }
        const BaselinePlaylist *other = m_after.findPlaylistByPath(mine.path);
        return other
            && ((own && there->second.putHereBySave)
                || (other->id != mine.id && !other->folder && there->second.count == 1 && isKind(there->second, false)
                    && sameList(*other, there->second)));
    }

    // The record has another one at `path` that rekordbox now has somewhere
    // else: Engine's there is that one, not yet renamed (#455).
    bool anothersPlace(std::uint32_t id, const std::string &path) const
    {
        return std::any_of(m_record.playlists.begin(), m_record.playlists.end(), [&](const BaselinePlaylist &p) {
            const BaselinePlaylist *now = p.id != id && p.path == path ? m_after.findPlaylist(p.id) : nullptr;
            return now && now->path != path;
        });
    }

    void playlistsMadeOrRenamed()
    {
        // Folders before what is in them.
        std::vector<std::pair<std::size_t, const BaselinePlaylist *>> order;
        for (const auto &playlist : m_after.playlists) {
            std::size_t depth = 0;
            std::set<std::uint32_t> seen;
            for (const BaselinePlaylist *at = &playlist; at && at->parentId != 0 && seen.insert(at->id).second;) {
                at = m_after.findPlaylist(at->parentId);
                ++depth;
            }
            order.emplace_back(depth, &playlist);
        }
        std::stable_sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &[depth, playlist] : order) {
            const BaselinePlaylist *was = m_before.findPlaylist(playlist->id);
            const std::string key = playlistItemKey(playlist->id);
            const std::string title = titleOf(m_after, *playlist);
            const bool own = !was || titleOf(m_before, *was) != title || was->parentId != playlist->parentId
                || was->folder != playlist->folder;
            BaselinePlaylist *mine = recorded(playlist->id);
            const auto noteRename = [&] {
                if (was && placeOf(m_before, *was) != PlaylistPlace{playlist->parentId, title}) {
                    const BaselinePlaylist *exported = m_exported.findPlaylist(playlist->id);
                    noteRenamedHere(m_record, playlist->id, m_before.pdbSequence, m_after.pdbSequence,
                                    exported ? placeOf(m_exported, *exported) : placeOf(m_before, *was),
                                    {playlist->parentId, title});
                }
            };
            if (mine && !was) {
                // The record's, which export.pdb had lost: the save put it
                // back (#559, review MUST 3).
                origin(key, ItemOrigin::Seabass);
            }
            const bool sameName = mine && titleOf(m_record, *mine) == title && mine->parentId == playlist->parentId;
            if (sameName && mine->folder == playlist->folder) {
                noteRename();
                continue;  // at most moved along with a folder
            }
            const auto path = recordPath(playlist->parentId, title);
            const EngineAfterSave::Node *node =
                path ? engineAt(*path, recordTitles(playlist->parentId, title)) : nullptr;
            bool take = node && isKind(*node, playlist->folder);
            if (!mine) {
                take = take
                    && ((own && node->putHereBySave)
                        || (!anothersPlace(playlist->id, *path) && (playlist->folder || sameList(*playlist, *node))));
                if (take) {
                    BaselinePlaylist made;
                    made.id = playlist->id;
                    made.parentId = playlist->parentId;
                    made.folder = playlist->folder;
                    made.path = *path;
                    m_record.playlists.push_back(std::move(made));
                    taken(key, was != nullptr);
                }
            } else {
                take = take && (sameName || leftItsPath(*mine, own));
                if (take) {
                    const std::string from = mine->path + "/";
                    mine->path = *path;
                    mine->parentId = playlist->parentId;
                    // Tracks put straight into a folder make it a playlist
                    // here, and taking them out a folder again (#361).
                    mine->folder = playlist->folder;
                    if (mine->folder) {
                        mine->members.clear();
                    }
                    for (auto &inside : m_record.playlists) {
                        if (inside.path.rfind(from, 0) == 0 && isBelow(m_record, inside, playlist->id)) {
                            inside.path = *path + "/" + inside.path.substr(from.size());
                        }
                    }
                    noteRename();
                }
            }
            if (!take) {
                m_open.insert(playlist->id);
            }
            note(take, key);
        }
    }

    void playlistsGone()
    {
        std::set<std::uint32_t> gone;
        for (const auto &mine : m_record.playlists) {
            if (m_after.findPlaylist(mine.id)) {
                continue;
            }
            const bool take = leftItsPath(mine, m_before.findPlaylist(mine.id) != nullptr);
            if (take) {
                gone.insert(mine.id);
            }
        }
        for (const auto &mine : std::vector<BaselinePlaylist>(m_record.playlists)) {
            if (!m_after.findPlaylist(mine.id)) {
                note(gone.contains(mine.id), playlistItemKey(mine.id));
            }
        }
        for (const auto &mine : m_record.playlists) {
            if (gone.contains(mine.id)) {
                for (const auto &member : mine.members) {
                    origin(memberItemKey(mine.id, member), ItemOrigin::Rekordbox);
                }
                origin(playlistItemKey(mine.id), ItemOrigin::Rekordbox);
            }
        }
        std::erase_if(m_record.playlists, [&](const BaselinePlaylist &p) { return gone.contains(p.id); });
    }

    // With its name or place still open, the recorded one and rekordbox's of
    // the id, or Engine's at the recorded path, may be two playlists: none
    // of the tracks shared, as the planner tells it, the path another's, or
    // the id given out anew by this save.
    bool maybeAnother(const BaselinePlaylist &mine, const BaselinePlaylist &playlist) const
    {
        const BaselinePlaylist *there = m_after.findPlaylistByPath(mine.path);
        if (!m_before.findPlaylist(mine.id) || (there && there->id != mine.id)) {
            return true;
        }
        const std::set<std::string> recordedKeys(mine.members.begin(), mine.members.end());
        return !mine.members.empty() && !playlist.members.empty()
            && std::none_of(playlist.members.begin(), playlist.members.end(),
                            [&](const std::string &key) { return recordedKeys.contains(key); });
    }

    // members(), and the note of an order the save changed (#571). An answer
    // to keep Engine's over the order still noted holds.
    void membersAndOrder(const BaselinePlaylist &playlist)
    {
        const BaselinePlaylist *mine = recorded(playlist.id);
        const std::vector<std::string> had = mine ? mine->members : std::vector<std::string>();
        const std::string key = orderItemKey(playlist.id);
        const auto answer = m_record.declined.find(key);
        const std::string kept = answer == m_record.declined.end() ? std::string() : answer->second;
        members(playlist);
        if (const BaselinePlaylist *was = m_before.findPlaylist(playlist.id)) {
            noteReorderedHere(m_record, playlist.id, m_before.pdbSequence, m_after.pdbSequence, was->members,
                              playlist.members, mine ? had : was->members);
        }
        if (const auto note = reorderedHere(m_record, playlist.id);
            note && !kept.empty() && kept == engineUpdateStateHash(reorderedHereState(*note))) {
            m_record.declined.emplace(key, kept);
        }
    }

    void members(const BaselinePlaylist &playlist)
    {
        BaselinePlaylist *mine = recorded(playlist.id);
        const BaselinePlaylist *was = m_before.findPlaylist(playlist.id);
        if (mine && !mine->folder) {
            // An entry the record has that export.pdb had lost: the save put
            // it back (#559, review MUST 3).
            const std::set<std::string> exported =
                was ? std::set<std::string>(was->members.begin(), was->members.end()) : std::set<std::string>();
            const std::set<std::string> had(mine->members.begin(), mine->members.end());
            for (const auto &key : playlist.members) {
                if (had.contains(key) && !exported.contains(key)) {
                    origin(memberItemKey(playlist.id, key), ItemOrigin::Seabass);
                }
            }
        }
        if (!mine || mine->folder || mine->members == playlist.members) {
            return;  // its own item said so, or nothing to say
        }
        const bool open = m_open.contains(playlist.id) && maybeAnother(*mine, playlist);
        if (open && (!was || titleOf(m_before, *was) != titleOf(m_after, playlist))) {
            return;
        }
        const auto *node = engineAt(mine->path, recordTitles(mine->parentId, titleOf(m_record, *mine)));
        if (node && sameList(playlist, *node)) {
            const std::set<std::string> had(mine->members.begin(), mine->members.end());
            const std::set<std::string> list(playlist.members.begin(), playlist.members.end());
            const std::set<std::string> earlier =
                was ? std::set<std::string>(was->members.begin(), was->members.end()) : std::set<std::string>();
            for (const auto &key : had) {
                if (!list.contains(key)) {
                    origin(memberItemKey(playlist.id, key), ItemOrigin::Rekordbox);
                }
            }
            for (const auto &key : list) {
                if (!had.contains(key)) {
                    taken(memberItemKey(playlist.id, key), earlier.contains(key));
                }
            }
            mine->members = playlist.members;
            note(true, orderItemKey(playlist.id));
            for (const auto &key : playlist.members) {
                m_record.declined.erase(memberItemKey(playlist.id, key));
                m_record.declined.erase(leftOpenKey(memberItemKey(playlist.id, key)));
            }
            return;
        }
        const std::vector<std::string> now = firstOccurrences(playlist.members);
        const std::set<std::string> nowSet(now.begin(), now.end());
        const std::set<std::string> wasSet =
            was ? std::set<std::string>(was->members.begin(), was->members.end()) : std::set<std::string>();
        const std::vector<std::string> theirs = node ? node->members : std::vector<std::string>();
        const std::set<std::string> theirSet(theirs.begin(), theirs.end());

        for (const auto &key : firstOccurrences(mine->members)) {
            if (nowSet.contains(key)) {
                continue;
            }
            const bool gone =
                node && !theirSet.contains(key) && !twiceInEngine(key) && (!open || wasSet.contains(key));
            if (gone) {
                std::erase(mine->members, key);
                origin(memberItemKey(playlist.id, key), ItemOrigin::Rekordbox);
            }
            note(gone, memberItemKey(playlist.id, key));
        }

        // The order of those the record and rekordbox have.
        std::set<std::string> kept;
        for (const auto &key : mine->members) {
            if (nowSet.contains(key)) {
                kept.insert(key);
            }
        }
        if (onlyThose(mine->members, kept) != onlyThose(playlist.members, kept)) {
            std::set<std::string> shared;
            bool clear = node != nullptr;
            for (const auto &key : kept) {
                clear = clear && !twiceInEngine(key) && std::count(playlist.members.begin(), playlist.members.end(), key) == 1
                    && std::count(theirs.begin(), theirs.end(), key) <= 1
                    && std::count(mine->members.begin(), mine->members.end(), key) == 1;
                if (theirSet.contains(key)) {
                    shared.insert(key);
                }
            }
            const std::vector<std::string> wanted = onlyThose(now, shared);
            const bool own = was && onlyThose(was->members, shared) != wanted;
            const bool take = clear && onlyThose(theirs, shared) == wanted && onlyThose(mine->members, shared) != wanted
                && (!open || own);
            if (take) {
                std::size_t at = 0;
                for (auto &key : mine->members) {
                    if (shared.contains(key)) {
                        key = wanted[at++];
                    }
                }
                note(true, orderItemKey(playlist.id));
            } else if (clear && was && (!open || own) && takeOwnMoves(*mine, *was, now, theirs, shared)) {
                // Engine's own order stays its own: nothing for rekordbox to
                // say on it, and only something left if rekordbox's still is.
                // Either way the record changed, which the count says, or a
                // save over a record that is not current would not write it.
                if (onlyThose(mine->members, kept) != onlyThose(playlist.members, kept)) {
                    ++m_result.taken;
                    note(false, orderItemKey(playlist.id));
                } else {
                    note(true, orderItemKey(playlist.id));
                }
            } else {
                note(false, orderItemKey(playlist.id));
            }
        }

        // Each new one after the nearest one before it that the record has.
        for (std::size_t i = 0; i < now.size(); ++i) {
            const std::string &key = now[i];
            if (std::find(mine->members.begin(), mine->members.end(), key) != mine->members.end()) {
                continue;
            }
            const bool take = theirSet.contains(key) && !twiceInEngine(key) && (!open || !wasSet.contains(key));
            if (take) {
                auto at = mine->members.begin();
                for (std::size_t j = i; j-- > 0;) {
                    const auto found = std::find(mine->members.begin(), mine->members.end(), now[j]);
                    if (found != mine->members.end()) {
                        at = found + 1;
                        break;
                    }
                }
                mine->members.insert(at, key);
                taken(memberItemKey(playlist.id, key), wasSet.contains(key));
            }
            note(take, memberItemKey(playlist.id, key));
        }
    }

    RekordboxBaseline &m_record;
    const RekordboxBaseline &m_exported;  // m_before with rekordbox's own names (#562)
    const RekordboxBaseline &m_before;
    const RekordboxBaseline &m_after;
    const EngineAfterSave &m_engine;
    const std::set<std::string> &m_held;
    std::set<std::uint32_t> m_open;  // playlists whose name or place is still to be synced
    AdoptedChanges m_result;
    std::vector<std::pair<std::string, ItemOrigin>> m_origins;
};

}  // namespace

bool ratingAndCommentSettled(std::optional<int> rekordboxRating, const std::string &rekordboxComment,
                             std::optional<int> engineRating, const std::string &engineComment)
{
    const auto rating = effectiveRating(rekordboxRating);
    return (!rating || rating == effectiveRating(engineRating))
        && (rekordboxComment.empty() || rekordboxComment == engineComment);
}

AdoptedChanges adoptAgreed(RekordboxBaseline &record, const RekordboxBaseline &before, const RekordboxBaseline &after,
                           const EngineAfterSave &engine, const std::set<std::string> &held)
{
    // What rekordbox had under a name of before Seabass's rename (#562) is
    // the record's playlist, wherever the export put it: unless this save
    // moved it there itself, or Engine has it back there too.
    RekordboxBaseline beforeHere;
    RekordboxBaseline afterHere;
    std::set<std::uint32_t> others;
    for (const auto &playlist : record.playlists) {
        const BaselinePlaylist *theirs = after.findPlaylist(playlist.id);
        const bool back = theirs && engine.playlists.contains(theirs->path) && !engine.playlists.contains(playlist.path);
        if (back || !keepsNameOfBefore(before, record, playlist.id)) {
            others.insert(playlist.id);
        }
    }
    const bool renames = others.size() < record.playlists.size();
    if (renames) {
        beforeHere = before;
        afterHere = after;
        nameAsHere(beforeHere, record, others);
        nameAsHere(afterHere, record, others);
    }
    AdoptedChanges changes =
        Agreement(record, renames ? beforeHere : before, renames ? afterHere : after, engine, held, before)
            .run();
    pruneItemOrigins(record);
    if (before.pdbSequence != after.pdbSequence) {
        followOwnSave(record, before.pdbSequence, after.pdbSequence);
    }
    return changes;
}

}  // namespace seabass::domain
