// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_comparison.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <tuple>
#include <utility>

#include "domain/cue_tolerance.hpp"

namespace seabass::domain
{

namespace
{

using Kind = StickDifference::Kind;
using Verdict = StickDifference::Verdict;
using Reason = NotCompared::Reason;

// Two readings of one cue: whole milliseconds here, sample offsets there.
constexpr double SameCueMs = 2.0;

struct Decision
{
    bool level = false;
    Verdict verdict = Verdict::Ask;
    bool bothChanged = false;
};

// The one rule. `same` compares two values, `empty` tells one that is not
// there; `note` nullptr where the note has no entry.
template<typename T, typename Same, typename Empty>
Decision decide(const T &a, const T &b, const T *note, Same &&same, Empty &&empty)
{
    if (same(a, b)) {
        return {true};
    }
    if (note == nullptr) {
        return {false, empty(b) ? Verdict::TakeFromA : empty(a) ? Verdict::BackupsOwn : Verdict::Ask, false};
    }
    if (same(b, *note)) {
        return {false, empty(a) ? Verdict::RemovedOnA : Verdict::TakeFromA, false};
    }
    if (same(a, *note)) {
        return {false, Verdict::BackupsOwn, false};
    }
    return {false, Verdict::Ask, true};
}

Decision decideText(const std::string &a, const std::string &b, const std::string &note)
{
    return decide(a, b, note.empty() ? nullptr : &note, std::equal_to<>(), [](const std::string &text) { return text.empty(); });
}

std::string nameOf(const CuePoint &cue)
{
    return isEngineDefaultCueName(cue) ? std::string() : withoutTrailingNuls(cue.comment);
}

using MaybeCue = std::optional<CuePoint>;

bool sameCue(const MaybeCue &a, const MaybeCue &b)
{
    return a.has_value() == b.has_value() && (!a || (sameCuePlace(*a, *b, SameCueMs) && nameOf(*a) == nameOf(*b)));
}

Decision decideCue(const MaybeCue &a, const MaybeCue &b, const CuePoint *note)
{
    const MaybeCue before = note ? MaybeCue(*note) : std::nullopt;
    return decide(a, b, note ? &before : nullptr, sameCue, [](const MaybeCue &cue) { return !cue.has_value(); });
}

// The two differ by no more than a format may have rounded or shifted them.
// Without a note nothing says that anyone moved the cue.
bool onlyRounded(const MaybeCue &a, const MaybeCue &b)
{
    return a && b && sameCuePlace(*a, *b, CueFallbackToleranceMs) && nameOf(*a) == nameOf(*b);
}

std::string stateOf(const MaybeCue &cue)
{
    if (!cue) {
        return {};
    }
    return std::to_string(std::llround(cue->positionMs)) + (cue->isLoop ? "-" + std::to_string(std::llround(cue->loopEndMs)) : "")
        + " " + nameOf(*cue);
}

// Joined so that no two lists give one text.
std::string joined(const std::vector<std::string> &parts)
{
    std::string text;
    for (const std::string &part : parts) {
        text += std::to_string(part.size()) + ":" + part;
    }
    return text;
}

// A pad. Engine has a cue and a loop on each, rekordbox one of the two.
using Pad = std::pair<int, bool>;

std::optional<std::map<Pad, CuePoint>> padsOf(const std::vector<CuePoint> &cues, bool engine)
{
    std::map<Pad, CuePoint> pads;
    for (const CuePoint &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot && !pads.emplace(Pad(cue.hotCueNumber, engine && cue.isLoop), cue).second) {
            return std::nullopt;
        }
    }
    return pads;
}

std::vector<CuePoint> memoryCuesOf(const std::vector<CuePoint> &cues)
{
    std::vector<CuePoint> memory;
    std::copy_if(cues.begin(), cues.end(), std::back_inserter(memory),
                 [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; });
    return memory;
}

// For each of `cues` the one of `others` at its place, the nearest pairs
// first and none taken twice.
std::vector<std::optional<std::size_t>> nearest(const std::vector<CuePoint> &cues, const std::vector<CuePoint> &others)
{
    std::vector<std::tuple<double, std::size_t, std::size_t>> pairs;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        for (std::size_t j = 0; j < others.size(); ++j) {
            if (sameCuePlace(cues[i], others[j], CueFallbackToleranceMs)) {
                pairs.emplace_back(std::abs(cues[i].positionMs - others[j].positionMs), i, j);
            }
        }
    }
    std::sort(pairs.begin(), pairs.end());
    std::vector<std::optional<std::size_t>> of(cues.size());
    std::vector<bool> taken(others.size());
    for (const auto &[distance, i, j] : pairs) {
        if (!of[i] && !taken[j]) {
            of[i] = j;
            taken[j] = true;
        }
    }
    return of;
}

template<typename Map, typename Key>
auto *entryOf(Map &map, const Key &key)
{
    const auto found = map.find(key);
    return found == map.end() ? nullptr : &found->second;
}

class Walk
{
public:
    Walk(const ComparedStick &a, const ComparedStick &b, const TrackPairing &pairing, const SticksInCommon *note)
        : m_a(a), m_b(b), m_pairing(pairing)
    {
        if (note != nullptr) {
            m_note = *note;
        }
        for (const TrackPairing::Pair &pair : pairing.same) {
            m_onB[pair.placeOnA] = pair.placeOnB;
            m_onA[pair.placeOnB] = pair.placeOnA;
        }
        for (const auto &[format, library] : b) {
            for (const ComparedRow &row : library.rows) {
                m_placesOnB.insert(row.place);
            }
            m_unplacedOnB = m_unplacedOnB || library.someRowsUnplaced || library.unreadable;
        }
        for (const auto &[format, library] : a) {
            for (const ComparedRow &row : library.rows) {
                m_placesOnA.insert(row.place);
            }
        }
        followMovedFiles();
        m_out.inCommon = m_note;
    }

    StickComparison run(const std::set<std::string> &declinedNow)
    {
        std::set<std::string> formats;
        for (const ComparedStick *stick : {&m_a, &m_b}) {
            for (const auto &[format, library] : *stick) {
                formats.insert(format);
            }
        }
        for (const std::string &format : formats) {
            const ComparedLibrary *onA = entryOf(m_a, format);
            const ComparedLibrary *onB = entryOf(m_b, format);
            if ((onA && onA->unreadable) || (onB && onB->unreadable)) {
                leaveOut(Reason::LibraryUnreadable, format);
            } else if (onA == nullptr || onB == nullptr) {
                leaveOut(onA ? Reason::LibraryOnlyOnA : Reason::LibraryOnlyOnB, format);
            } else {
                m_format = format;
                tracks(*onA, *onB);
                playlists(*onA, *onB);
            }
        }
        std::erase_if(m_out.inCommon.tracks, [](const auto &entry) { return entry.second.rows.empty(); });
        remember(declinedNow);
        return std::move(m_out);
    }

private:
    // A track's name in the note and in keys: its place on B. One only A has
    // goes by the place the note gives it, if B then has nothing there.
    std::string idOfA(const std::string &placeOnA) const
    {
        if (const std::string *place = entryOf(m_onB, placeOnA)) {
            return *place;
        }
        const std::string *noted = entryOf(m_notedByA, placeOnA);
        return noted != nullptr && !m_placesOnB.contains(*noted) ? *noted : "A" + placeOnA;
    }

    // A file moved on either stick keeps its entry in the note.
    void followMovedFiles()
    {
        for (const auto &[placeOnB, track] : m_note.tracks) {
            m_notedByA.emplace(track.placeOnA, placeOnB);
        }
        for (const TrackPairing::Pair &pair : m_pairing.same) {
            const std::string *noted = entryOf(m_notedByA, pair.placeOnA);
            if (m_note.tracks.contains(pair.placeOnB) || noted == nullptr || m_placesOnB.contains(*noted)) {
                continue;
            }
            const std::string before = *noted;
            auto entry = m_note.tracks.extract(before);
            entry.key() = pair.placeOnB;
            m_note.tracks.insert(std::move(entry));
            m_notedByA[pair.placeOnA] = pair.placeOnB;
            for (auto &[format, playlists] : m_note.playlists) {
                for (auto &[titles, playlist] : playlists) {
                    for (SticksInCommon::Member &member : playlist.members) {
                        if (member.placeOnB == before) {
                            member.placeOnB = pair.placeOnB;
                        }
                    }
                }
            }
        }
    }

    void leaveOut(Reason reason, const std::string &format, const std::string &placeOnA = {}, const std::string &placeOnB = {},
                  const std::vector<std::string> &titles = {})
    {
        m_out.notCompared.push_back({reason, format, placeOnA, placeOnB, titles});
    }

    void add(StickDifference difference, const Decision &decision, const std::string &id, const std::string &detail,
             std::string stateOnA)
    {
        difference.verdict = decision.verdict;
        difference.bothChanged = decision.bothChanged;
        difference.format = m_format;
        difference.key = joined({m_format, std::to_string(static_cast<int>(difference.kind)), id, detail});
        difference.stateOnA = std::move(stateOnA);
        const std::string *declined = entryOf(m_note.declined, difference.key);
        difference.declinedBefore = declined != nullptr && *declined == difference.stateOnA;
        m_out.differences.push_back(std::move(difference));
    }

    // The library's rows by place; those of a file it has twice are left out.
    std::map<std::string, const ComparedRow *> rowsOf(const ComparedLibrary &library, bool onA)
    {
        std::map<std::string, const ComparedRow *> rows;
        std::set<std::string> &twice = onA ? m_twiceOnA : m_twiceOnB;
        twice.clear();
        for (const ComparedRow &row : library.rows) {
            if (!rows.emplace(row.place, &row).second && twice.insert(row.place).second) {
                leaveOut(Reason::TwoRows, m_format, onA ? row.place : "", onA ? "" : row.place);
            }
        }
        return rows;
    }

    bool leftOutOnA(const std::string &place) const
    {
        const std::string *onB = entryOf(m_onB, place);
        return m_pairing.leftOutOnA.contains(place) || m_twiceOnA.contains(place) || (onB && m_twiceOnB.contains(*onB));
    }
    bool leftOutOnB(const std::string &place) const
    {
        const std::string *onA = entryOf(m_onA, place);
        return m_pairing.leftOutOnB.contains(place) || m_twiceOnB.contains(place) || (onA && m_twiceOnA.contains(*onA));
    }

    void tracks(const ComparedLibrary &a, const ComparedLibrary &b)
    {
        m_otherVersion.clear();
        const auto rowsOnA = rowsOf(a, true);
        const auto rowsOnB = rowsOf(b, false);
        for (const auto &[place, row] : rowsOnA) {
            if (leftOutOnA(place)) {
                continue;
            }
            const std::string *pair = entryOf(m_onB, place);
            const auto other = pair ? rowsOnB.find(*pair) : rowsOnB.end();
            if (other != rowsOnB.end()) {
                compareRows(*row, *other->second);
            } else {
                onlyOnA(place, pair ? *pair : std::string(), b);
            }
        }
        for (const auto &[place, row] : rowsOnB) {
            const std::string *pair = entryOf(m_onA, place);
            if (!leftOutOnB(place) && !(pair && rowsOnA.contains(*pair))) {
                onlyOnB(*row, pair ? *pair : std::string(), a, b);
            }
        }
        // An entry of a track neither has in this library any more says
        // nothing: should it come back, it is new.
        if (!a.someRowsUnplaced && !b.someRowsUnplaced) {
            for (auto &[placeOnB, track] : m_out.inCommon.tracks) {
                if (!rowsOnB.contains(placeOnB) && !rowsOnA.contains(track.placeOnA)) {
                    track.rows.erase(m_format);
                }
            }
        }
    }

    // What the note says of the track in this library, nullptr for nothing.
    const SticksInCommon::Row *noted(const std::string &id) const
    {
        const auto *track = entryOf(m_note.tracks, id);
        return track ? entryOf(track->rows, m_format) : nullptr;
    }

    void onlyOnA(const std::string &placeOnA, const std::string &placeOnB, const ComparedLibrary &b)
    {
        if (b.someRowsUnplaced || (placeOnB.empty() && m_unplacedOnB)) {
            leaveOut(Reason::TrackNotTold, m_format, placeOnA, placeOnB);
            return;
        }
        const std::string id = idOfA(placeOnA);
        StickDifference difference;
        difference.placeOnA = placeOnA;
        difference.placeOnB = placeOnB;
        Decision decision{false, noted(id) ? Verdict::BackupsOwn : Verdict::TakeFromA};
        // B has a file where the note has this one, and it was not taken for
        // it: another version on one of them.
        const std::string *before = entryOf(m_notedByA, placeOnA);
        if (placeOnB.empty() && before != nullptr && m_placesOnB.contains(*before)) {
            decision = {false, Verdict::Ask, false};
            m_otherVersion.insert(id);
        }
        add(std::move(difference), decision, id, {}, "there");
    }

    void onlyOnB(const ComparedRow &row, const std::string &placeOnA, const ComparedLibrary &a, const ComparedLibrary &b)
    {
        if (a.someRowsUnplaced) {
            leaveOut(Reason::TrackNotTold, m_format, placeOnA, row.place);
            return;
        }
        StickDifference difference;
        difference.placeOnA = placeOnA;
        difference.placeOnB = row.place;
        Decision decision{false, Verdict::BackupsOwn};
        if (const SticksInCommon::Row *before = noted(row.place)) {
            const std::string &was = m_note.tracks.at(row.place).placeOnA;
            const bool anotherVersion = placeOnA.empty() && m_placesOnA.contains(was);
            const bool changed = !anotherVersion && changedOnB(row, *before, b);
            if (anotherVersion) {
                m_otherVersion.insert(row.place);
            }
            decision = anotherVersion || changed ? Decision{false, Verdict::Ask} : Decision{false, Verdict::RemovedOnA};
        }
        add(std::move(difference), decision, row.place, {}, {});
    }

    // Whether B's row has anything the note does not have of it: work done on
    // B since, which goes with the track if it is removed.
    bool changedOnB(const ComparedRow &row, const SticksInCommon::Row &before, const ComparedLibrary &b) const
    {
        if (row.rating != before.rating || row.comment != before.comment || row.genre != before.genre || row.cuesUnread
            || row.cues.size() != before.cues.size() || (row.grid && *row.grid != before.grid)
            || (row.waveforms && *row.waveforms != before.waveforms)) {
            return true;
        }
        std::vector<bool> found(before.cues.size());
        for (const CuePoint &cue : row.cues) {
            std::size_t i = 0;
            while (i < found.size()
                   && (found[i] || cue.kind != before.cues[i].kind || cue.hotCueNumber != before.cues[i].hotCueNumber
                       || !sameCue(cue, before.cues[i]))) {
                ++i;
            }
            if (i == found.size()) {
                return true;
            }
            found[i] = true;
        }
        const auto *lists = entryOf(m_note.playlists, m_format);
        return std::any_of(b.playlists.begin(), b.playlists.end(), [&](const ComparedPlaylist &playlist) {
            if (std::find(playlist.members.begin(), playlist.members.end(), row.place) == playlist.members.end()) {
                return false;
            }
            const auto *list = lists ? entryOf(*lists, playlist.titles) : nullptr;
            return list == nullptr
                || std::none_of(list->members.begin(), list->members.end(),
                                [&](const SticksInCommon::Member &member) { return member.placeOnB == row.place; });
        });
    }

    void compareRows(const ComparedRow &a, const ComparedRow &b)
    {
        const SticksInCommon::Row *noteRow = noted(b.place);
        const SticksInCommon::Row before = noteRow ? *noteRow : SticksInCommon::Row();
        SticksInCommon::Track &track = m_out.inCommon.tracks[b.place];
        track.placeOnA = a.place;
        SticksInCommon::Row &next = track.rows[m_format];

        const auto differs = [&](Kind kind, const Decision &decision, const std::string &detail, std::string stateOnA,
                                 const MaybeCue &cueOnA = {}, const MaybeCue &cueOnB = {}) {
            StickDifference difference;
            difference.kind = kind;
            difference.placeOnA = a.place;
            difference.placeOnB = b.place;
            difference.cueOnA = cueOnA;
            difference.cueOnB = cueOnB;
            add(std::move(difference), decision, b.place, detail, std::move(stateOnA));
        };
        const auto text = [&](Kind kind, const std::string &onA, const std::string &onB, const std::string &noted, std::string &to) {
            if (const Decision decision = decideText(onA, onB, noted); decision.level) {
                to = onA;
            } else {
                differs(kind, decision, {}, onA);
            }
        };

        const Decision rating = decide(a.rating, b.rating, before.rating ? &before.rating : nullptr, std::equal_to<>(),
                                       [](const std::optional<int> &value) { return !value.has_value(); });
        if (rating.level) {
            next.rating = a.rating;
        } else {
            differs(Kind::Rating, rating, {}, a.rating ? std::to_string(*a.rating) : std::string());
        }
        text(Kind::Comment, a.comment, b.comment, before.comment, next.comment);
        text(Kind::Genre, a.genre, b.genre, before.genre, next.genre);
        if (a.grid && b.grid) {
            text(Kind::Grid, *a.grid, *b.grid, before.grid, next.grid);
        }
        if (a.waveforms && b.waveforms) {
            text(Kind::Waveforms, *a.waveforms, *b.waveforms, before.waveforms, next.waveforms);
        }

        const bool engine = m_format == "engine";
        const auto padsOnA = padsOf(a.cues, engine);
        const auto padsOnB = padsOf(b.cues, engine);
        if (a.cuesUnread || b.cuesUnread || anyCueAtAGuess(a.cues) || anyCueAtAGuess(b.cues)) {
            leaveOut(Reason::CuesUnread, m_format, a.place, b.place);
        } else if (!padsOnA || !padsOnB) {
            leaveOut(Reason::TwoCuesOnAPad, m_format, a.place, b.place);
        } else {
            next.cues.clear();
            const auto settle = [&](Kind kind, const MaybeCue &onA, const MaybeCue &onB, const CuePoint *noted, const std::string &detail) {
                const Decision decision = decideCue(onA, onB, noted);
                if (decision.level) {
                    if (onB) {
                        next.cues.push_back(*onB);
                    }
                    return;
                }
                if (noted != nullptr) {
                    next.cues.push_back(*noted);
                } else if (onlyRounded(onA, onB)) {
                    return;
                }
                differs(kind, decision, detail, stateOf(onA), onA, onB);
            };
            hotCues(*padsOnA, *padsOnB, before.cues, engine, settle);
            memoryCues(memoryCuesOf(a.cues), memoryCuesOf(b.cues), memoryCuesOf(before.cues), settle);
        }
    }

    template<typename Settle>
    void hotCues(const std::map<Pad, CuePoint> &a, const std::map<Pad, CuePoint> &b, const std::vector<CuePoint> &before, bool engine,
                 Settle &&settle)
    {
        const auto noted = padsOf(before, engine).value_or(std::map<Pad, CuePoint>());
        std::set<Pad> pads;
        for (const auto *side : {&a, &b}) {
            for (const auto &[pad, cue] : *side) {
                pads.insert(pad);
            }
        }
        for (const Pad &pad : pads) {
            const CuePoint *onA = entryOf(a, pad);
            const CuePoint *onB = entryOf(b, pad);
            settle(Kind::HotCue, onA ? MaybeCue(*onA) : std::nullopt, onB ? MaybeCue(*onB) : std::nullopt, entryOf(noted, pad),
                   std::to_string(pad.first) + (pad.second ? "L" : ""));
        }
    }

    // Memory cues have no number: one is another's if it is at its place.
    template<typename Settle>
    void memoryCues(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, const std::vector<CuePoint> &before, Settle &&settle)
    {
        const auto pairs = nearest(a, b);
        std::vector<std::pair<MaybeCue, MaybeCue>> cues;
        std::vector<CuePoint> places;  // to look for in the note
        std::vector<bool> paired(b.size());
        for (std::size_t i = 0; i < a.size(); ++i) {
            cues.emplace_back(a[i], pairs[i] ? MaybeCue(b[*pairs[i]]) : std::nullopt);
            // Whichever of the two is still where the note has it.
            const bool byB = pairs[i] && std::any_of(before.begin(), before.end(), [&](const CuePoint &cue) {
                                 return sameCuePlace(cue, b[*pairs[i]], SameCueMs);
                             });
            places.push_back(byB ? b[*pairs[i]] : a[i]);
            if (pairs[i]) {
                paired[*pairs[i]] = true;
            }
        }
        for (std::size_t j = 0; j < b.size(); ++j) {
            if (!paired[j]) {
                cues.emplace_back(std::nullopt, b[j]);
                places.push_back(b[j]);
            }
        }
        const auto noted = nearest(places, before);
        for (std::size_t i = 0; i < cues.size(); ++i) {
            settle(Kind::MemoryCue, cues[i].first, cues[i].second, noted[i] ? &before[*noted[i]] : nullptr,
                   std::to_string(std::llround(noted[i] ? before[*noted[i]].positionMs : places[i].positionMs)));
        }
    }

    using ByTitles = std::map<std::vector<std::string>, const ComparedPlaylist *>;

    ByTitles byTitles(const ComparedLibrary &library, std::set<std::vector<std::string>> &twice)
    {
        ByTitles lists;
        for (const ComparedPlaylist &playlist : library.playlists) {
            if (!lists.emplace(playlist.titles, &playlist).second && twice.insert(playlist.titles).second) {
                leaveOut(Reason::TwoPlaylists, m_format, {}, {}, playlist.titles);
            }
        }
        return lists;
    }

    std::vector<std::string> idsOnA(const ComparedPlaylist &playlist) const
    {
        std::vector<std::string> ids;
        for (const std::string &place : playlist.members) {
            ids.push_back(idOfA(place));
        }
        return ids;
    }

    void playlists(const ComparedLibrary &a, const ComparedLibrary &b)
    {
        std::set<std::vector<std::string>> twice;
        const ByTitles onA = byTitles(a, twice);
        const ByTitles onB = byTitles(b, twice);
        const auto *lists = entryOf(m_note.playlists, m_format);
        const auto notedList = [&](const std::vector<std::string> &titles) { return lists ? entryOf(*lists, titles) : nullptr; };
        const std::size_t first = m_out.differences.size();
        for (const auto &[titles, playlist] : onA) {
            if (twice.contains(titles)) {
                continue;
            }
            const auto other = onB.find(titles);
            if (other == onB.end()) {
                StickDifference difference;
                difference.kind = Kind::Playlist;
                difference.titles = titles;
                add(std::move(difference), {false, notedList(titles) ? Verdict::BackupsOwn : Verdict::TakeFromA}, joined(titles), {},
                    "there " + joined(idsOnA(*playlist)));
            } else if (playlist->folder != other->second->folder) {
                leaveOut(Reason::FolderAndPlaylist, m_format, {}, {}, titles);
            } else {
                comparePlaylists(*playlist, *other->second, notedList(titles));
            }
        }
        for (const auto &[titles, playlist] : onB) {
            if (twice.contains(titles) || onA.contains(titles)) {
                continue;
            }
            Decision decision{false, Verdict::BackupsOwn};
            if (const SticksInCommon::Playlist *before = notedList(titles)) {
                const bool asItWas = !playlist->membersUnread && playlist->folder == before->folder
                    && std::equal(playlist->members.begin(), playlist->members.end(), before->members.begin(), before->members.end(),
                                  [](const std::string &place, const SticksInCommon::Member &member) {
                                      return member.placed && member.placeOnB == place;
                                  });
                decision = asItWas ? Decision{false, Verdict::RemovedOnA} : Decision{false, Verdict::Ask};
            }
            StickDifference difference;
            difference.kind = Kind::Playlist;
            difference.titles = titles;
            add(std::move(difference), decision, joined(titles), {}, {});
        }
        if (auto *next = entryOf(m_out.inCommon.playlists, m_format)) {
            std::erase_if(*next, [&](const auto &entry) { return !onA.contains(entry.first) && !onB.contains(entry.first); });
        }
        renamed(onA, onB, first);
    }

    void comparePlaylists(const ComparedPlaylist &a, const ComparedPlaylist &b, const SticksInCommon::Playlist *note)
    {
        SticksInCommon::Playlist &next = m_out.inCommon.playlists[m_format][a.titles];
        next.folder = a.folder;
        if (a.folder) {
            next.members.clear();
            return;
        }
        if (a.membersUnread || b.membersUnread) {
            leaveOut(Reason::MembersUnread, m_format, {}, {}, a.titles);
            return;
        }
        // The tracks each has, without those nothing is said about.
        std::vector<std::string> onA;
        std::vector<std::string> onB;
        std::map<std::string, std::string> placeOnA;
        bool repeats = false;
        std::set<std::string> silent;
        for (const std::string &place : a.members) {
            const std::string id = idOfA(place);
            if (leftOutOnA(place)) {
                silent.insert(id);
            } else if (placeOnA.emplace(id, place).second) {
                onA.push_back(id);
            } else {
                repeats = true;
            }
        }
        std::set<std::string> inB;
        for (const std::string &place : b.members) {
            if (leftOutOnB(place)) {
                silent.insert(place);
            } else if (inB.insert(place).second) {
                onB.push_back(place);
            } else {
                repeats = true;
            }
        }
        std::map<std::string, bool> before;  // id -> placed
        std::vector<std::string> orderBefore;
        for (const SticksInCommon::Member &member : note ? note->members : std::vector<SticksInCommon::Member>()) {
            before[member.placeOnB] = member.placed;
            if (member.placed) {
                orderBefore.push_back(member.placeOnB);
            }
        }

        const auto member = [&](const std::string &id, bool isOnA) {
            const bool known = before.contains(id);
            StickDifference difference;
            difference.kind = Kind::Member;
            difference.titles = a.titles;
            difference.placeOnA = isOnA ? placeOnA.at(id) : (entryOf(m_onA, id) ? m_onA.at(id) : std::string());
            difference.placeOnB = isOnA ? (entryOf(m_onB, placeOnA.at(id)) ? m_onB.at(placeOnA.at(id)) : std::string()) : id;
            const Verdict verdict = m_otherVersion.contains(id) ? Verdict::Ask
                : isOnA ? (known ? Verdict::BackupsOwn : Verdict::TakeFromA)
                                          : (known ? Verdict::RemovedOnA : Verdict::BackupsOwn);
            add(std::move(difference), {false, verdict}, joined(a.titles), id, isOnA ? "there" : "");
        };
        std::vector<std::string> commonOnA;
        std::vector<std::string> commonOnB;
        for (const std::string &id : onA) {
            if (inB.contains(id)) {
                commonOnA.push_back(id);
            } else {
                member(id, true);
            }
        }
        for (const std::string &id : onB) {
            if (placeOnA.contains(id)) {
                commonOnB.push_back(id);
            } else {
                member(id, false);
            }
        }

        const bool sameOrder = commonOnA == commonOnB && !repeats;
        if (!sameOrder) {
            order(a, b, commonOnA, commonOnB, orderBefore, note != nullptr && !repeats);
        }
        // The next note: what both have, placed where the order is alike;
        // and what it had of the rest, whose place no longer counts.
        std::vector<SticksInCommon::Member> members;
        const std::set<std::string> common(commonOnA.begin(), commonOnA.end());
        if (sameOrder) {
            for (const std::string &id : commonOnA) {
                members.push_back({id, true});
            }
        } else {
            for (const SticksInCommon::Member &was : note ? note->members : std::vector<SticksInCommon::Member>()) {
                if (common.contains(was.placeOnB)) {
                    members.push_back(was);
                }
            }
            for (const std::string &id : commonOnA) {
                if (!before.contains(id)) {
                    members.push_back({id, false});
                }
            }
        }
        for (const auto &[id, placed] : before) {
            if (!common.contains(id) && (placeOnA.contains(id) || inB.contains(id) || silent.contains(id))) {
                members.push_back({id, false});
            }
        }
        next.members = std::move(members);
    }

    void order(const ComparedPlaylist &a, const ComparedPlaylist &b, const std::vector<std::string> &onA,
               const std::vector<std::string> &onB, const std::vector<std::string> &before, bool known)
    {
        if (a.members.size() == b.members.size()
            && std::equal(a.members.begin(), a.members.end(), b.members.begin(),
                          [&](const std::string &placeA, const std::string &placeB) { return idOfA(placeA) == placeB; })) {
            return;  // a track in it twice, at the same places
        }
        // Against the note only for the tracks both have, and only if it has
        // a place for every one of them.
        const std::set<std::string> common(onA.begin(), onA.end());
        std::vector<std::string> was;
        std::copy_if(before.begin(), before.end(), std::back_inserter(was), [&](const std::string &id) { return common.contains(id); });
        Decision decision;
        if (known && was.size() == onA.size()) {
            decision = was == onB ? Decision{false, Verdict::TakeFromA}
                : was == onA      ? Decision{false, Verdict::BackupsOwn}
                                  : Decision{false, Verdict::Ask, true};
        }
        StickDifference difference;
        difference.kind = Kind::Order;
        difference.titles = a.titles;
        add(std::move(difference), decision, joined(a.titles), {}, joined(onA));
    }

    // One playlist gone from A and one new there with just its tracks: most
    // likely renamed or moved, and asked about as that.
    void renamed(const ByTitles &onA, const ByTitles &onB, std::size_t first)
    {
        std::map<std::string, std::vector<std::size_t>> gone;
        std::map<std::string, std::vector<std::size_t>> made;
        for (std::size_t i = first; i < m_out.differences.size(); ++i) {
            const StickDifference &one = m_out.differences[i];
            if (one.kind != Kind::Playlist || (one.verdict != Verdict::RemovedOnA && one.verdict != Verdict::TakeFromA)) {
                continue;
            }
            const bool removed = one.verdict == Verdict::RemovedOnA;
            const ComparedPlaylist &playlist = removed ? *onB.at(one.titles) : *onA.at(one.titles);
            if (!playlist.members.empty() && !playlist.membersUnread) {
                (removed ? gone : made)[joined(removed ? playlist.members : idsOnA(playlist))].push_back(i);
            }
        }
        std::set<std::size_t> settled;
        for (const auto &[members, from] : gone) {
            const auto to = made.find(members);
            if (to == made.end() || from.size() != 1 || to->second.size() != 1) {
                continue;
            }
            StickDifference difference;
            difference.kind = Kind::PlaylistRenamed;
            difference.titles = m_out.differences[to->second.front()].titles;
            difference.titlesOnB = m_out.differences[from.front()].titles;
            settled.insert({to->second.front(), from.front()});
            const std::string id = joined(difference.titlesOnB);
            std::string state = joined(difference.titles);
            add(std::move(difference), {}, id, {}, std::move(state));
        }
        for (auto it = settled.rbegin(); it != settled.rend(); ++it) {
            m_out.differences.erase(m_out.differences.begin() + static_cast<std::ptrdiff_t>(*it));
        }
    }

    void remember(const std::set<std::string> &declinedNow)
    {
        // Only for items that still differ, or whose library was not read.
        std::map<std::string, std::string> declined;
        for (const StickDifference &one : m_out.differences) {
            if (one.declinedBefore || declinedNow.contains(one.key)) {
                declined[one.key] = one.stateOnA;
            }
        }
        for (const NotCompared &out : m_out.notCompared) {
            if (out.reason != Reason::LibraryUnreadable) {
                continue;
            }
            const std::string prefix = joined({out.format});
            for (const auto &[key, state] : m_note.declined) {
                if (key.starts_with(prefix)) {
                    declined.emplace(key, state);
                }
            }
        }
        m_out.inCommon.declined = std::move(declined);
    }

    const ComparedStick &m_a;
    const ComparedStick &m_b;
    const TrackPairing &m_pairing;
    SticksInCommon m_note;
    StickComparison m_out;
    std::string m_format;  // of the library being compared
    std::map<std::string, std::string> m_onB;  // A's place -> B's, of one track
    std::map<std::string, std::string> m_onA;
    std::map<std::string, std::string> m_notedByA;  // the note's places on A -> B
    std::set<std::string> m_placesOnA;  // in any library
    std::set<std::string> m_placesOnB;
    std::set<std::string> m_twiceOnA;  // in this library
    std::set<std::string> m_twiceOnB;
    std::set<std::string> m_otherVersion;  // in this library: which file is meant is asked
    bool m_unplacedOnB = false;
};

}  // namespace

StickComparison compareSticks(const ComparedStick &a, const ComparedStick &b, const TrackPairing &pairing, const SticksInCommon *note,
                              const std::set<std::string> &declinedNow)
{
    return Walk(a, b, pairing, note).run(declinedNow);
}

}  // namespace seabass::domain
