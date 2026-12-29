// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/engine_update_planning.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "domain/engine_cue_translation.hpp"
#include "domain/junk_cue.hpp"
#include "domain/playlist_sync.hpp"
#include "domain/playlists_reordered_here.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

std::string parentPath(const std::string &path)
{
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string leafName(const std::string &path)
{
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::size_t depth(const std::string &path)
{
    return static_cast<std::size_t>(std::count(path.begin(), path.end(), '/'));
}

std::string starsText(std::optional<int> rating)
{
    if (!rating) {
        return "no rating";
    }
    return std::to_string(*rating) + (*rating == 1 ? " star" : " stars");
}

std::string quoted(const std::string &text)
{
    return "\"" + text + "\"";
}

// A value for a button: quoted, and cut after 32 bytes (never inside a
// UTF-8 sequence) so a long comment does not make a long button. The row's
// details give it in full.
std::string shortQuoted(const std::string &text)
{
    constexpr std::size_t Limit = 32;
    if (text.size() <= Limit) {
        return quoted(text);
    }
    std::size_t cut = Limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return quoted(text.substr(0, cut) + "...");
}

bool isHotCue(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot;
}

std::string wholeMs(double ms)
{
    return std::to_string(std::llround(ms));
}

// The canonical spelling of one cue for a state hash: kind, place and a
// loop's end, rounded to the millisecond. Colour and comment never take
// part (colour is carried, never compared).
std::string spellCue(const CuePoint &cue)
{
    return cue.isLoop ? "loop@" + wholeMs(cue.positionMs) + "-" + wholeMs(cue.loopEndMs)
                      : "cue@" + wholeMs(cue.positionMs);
}

std::vector<CuePoint> byPosition(std::vector<CuePoint> cues)
{
    std::stable_sort(cues.begin(), cues.end(),
                     [](const CuePoint &a, const CuePoint &b) { return a.positionMs < b.positionMs; });
    return cues;
}

// rekordbox's state of a pad: what it holds there, or none.
std::string padState(int pad, const std::vector<CuePoint> &cues)
{
    std::string state = "cue:hot:" + std::to_string(pad) + ":";
    if (cues.empty()) {
        return state + "none";
    }
    bool first = true;
    for (const CuePoint &cue : byPosition(cues)) {
        state += (first ? "" : ",") + spellCue(cue);
        first = false;
    }
    return state;
}

// rekordbox's state of a memory cue's place: the cue there, or none.
std::string memoryState(const CuePoint *cue)
{
    return cue ? std::string("cue:") + (cue->isLoop ? "loop:" : "memory:") + spellCue(*cue) : "cue:memory:none";
}

CuePoint padCue(int pad)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    return cue;
}

// "1:00.000", "loop 1:00.000", several joined; "empty" for none.
std::string places(const std::vector<CuePoint> &cues)
{
    if (cues.empty()) {
        return "empty";
    }
    std::string text;
    for (const CuePoint &cue : byPosition(cues)) {
        text += (text.empty() ? "" : ", ") + std::string(cue.isLoop ? "loop " : "") + formatCuePosition(cue.positionMs);
    }
    return text;
}

std::string memoryName(const CuePoint &cue)
{
    return std::string(cue.isLoop ? "the memory loop at " : "the memory cue at ") + formatCuePosition(cue.positionMs);
}

std::vector<std::string> keepOnly(const std::vector<std::string> &keys, const std::set<std::string> &allowed)
{
    std::vector<std::string> out;
    for (const auto &key : keys) {
        if (allowed.count(key)) {
            out.push_back(key);
        }
    }
    return out;
}

// The keys of a longest common subsequence of two lists of distinct keys:
// the members that keep their relative order. Everything else moved.
//
// One flat table of uint32 lengths, row-major, (n+1) by (m+1): a third of
// the memory of a vector of vectors of size_t and one allocation. The keys
// are distinct, so a[i] == b[j] is a lookup of where a[i] sits in b,
// done once per a[i] rather than a string compare per cell.
std::set<std::string> longestCommonOrder(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    const std::size_t n = a.size();
    const std::size_t m = b.size();
    const std::size_t width = m + 1;
    std::unordered_map<std::string_view, std::size_t> inB;
    inB.reserve(m);
    for (std::size_t j = 0; j < m; ++j) {
        inB.emplace(b[j], j);
    }
    constexpr std::size_t Nowhere = static_cast<std::size_t>(-1);
    std::vector<std::size_t> match(n, Nowhere);
    for (std::size_t i = 0; i < n; ++i) {
        if (const auto it = inB.find(a[i]); it != inB.end()) {
            match[i] = it->second;
        }
    }
    std::vector<std::uint32_t> length((n + 1) * width, 0);
    const auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t & { return length[i * width + j]; };
    for (std::size_t i = n; i-- > 0;) {
        for (std::size_t j = m; j-- > 0;) {
            at(i, j) = match[i] == j ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
        }
    }
    std::set<std::string> out;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < n && j < m) {
        if (match[i] == j) {
            out.insert(a[i]);
            ++i;
            ++j;
        } else if (at(i + 1, j) >= at(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    return out;
}

// Where the moved members of a playlist sit, said for one whose order
// Engine takes from rekordbox. `rc` and `ec` are the members both hold in
// each side's order, `moved` those out of the longest common order. When
// the moved members are one run in both, the row says where that run is
// on each side ("at the top", "at the bottom", "at positions 5 to 6",
// counted over the whole playlist); otherwise only how many move.
std::string describeOrderDifference(const std::vector<std::string> &rm, const std::vector<std::string> &em,
                                    const std::vector<std::string> &rc, const std::vector<std::string> &ec,
                                    const std::set<std::string> &moved, const std::string &engineName)
{
    const std::size_t n = moved.size();
    const std::string tracks = n == 1 ? std::string("1 track") : std::to_string(n) + " tracks";
    // The first and last index of the moved members in `list`, when they
    // are one run there.
    const auto run = [&](const std::vector<std::string> &list) -> std::optional<std::pair<std::size_t, std::size_t>> {
        std::optional<std::size_t> first;
        std::size_t last = 0;
        std::size_t count = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (moved.count(list[i])) {
                if (!first) {
                    first = i;
                }
                last = i;
                ++count;
            }
        }
        if (!first || last - *first + 1 != count) {
            return std::nullopt;
        }
        return std::make_pair(*first, last);
    };
    const auto rRun = run(rm);
    const auto eRun = run(em);
    if (n == 0 || !run(rc) || !run(ec) || !rRun || !eRun || *rRun == *eRun) {
        return "The two orders differ (" + tracks + (n == 1 ? " moves" : " move") + "); " + engineName
            + " takes rekordbox's order";
    }
    const auto end = [](const std::pair<std::size_t, std::size_t> &at, std::size_t size) -> std::optional<std::string> {
        if (at.first == 0) {
            return std::string("at the top");
        }
        if (at.second + 1 == size) {
            return std::string("at the bottom");
        }
        return std::nullopt;
    };
    const auto places = [](const std::pair<std::size_t, std::size_t> &at) {
        return at.first == at.second ? std::to_string(at.first + 1)
                                     : std::to_string(at.first + 1) + " to " + std::to_string(at.second + 1);
    };
    const std::string positions = rRun->first == rRun->second ? "at position " : "at positions ";
    const auto rEnd = end(*rRun, rm.size());
    const auto eEnd = end(*eRun, em.size());
    const std::string where = rEnd ? *rEnd + " in rekordbox and " + (eEnd ? *eEnd : positions + places(*eRun))
                              : eEnd ? positions + places(*rRun) + " in rekordbox and " + *eEnd
                                     : positions + places(*rRun) + " in rekordbox and " + places(*eRun);
    return tracks + (n == 1 ? " sits " : " sit ") + where + " in " + engineName + "; " + engineName
        + " takes rekordbox's order";
}

EngineUpdateItemHeader makeHeader(std::string key, bool checked, bool conflict, EngineUpdateReason reason,
                                  std::string text, const std::string &state,
                                  std::vector<std::string> dependsOn = {})
{
    EngineUpdateItemHeader header;
    header.key = std::move(key);
    header.checkedByDefault = checked;
    header.conflict = conflict;
    header.reason = reason;
    header.reasonText = std::move(text);
    header.dependsOn = std::move(dependsOn);
    header.rekordboxState = engineUpdateStateHash(state);
    return header;
}

// Calls `f` on every vector of rows that can be written or decided.
template<typename F>
void eachDecidable(EngineUpdateProposal &p, F &&f)
{
    f(p.playlistsToCreate);
    f(p.tracksToAdd);
    f(p.playlistsToRename);
    f(p.membership);
    f(p.metadataToEngine);
    f(p.cuesToEngine);
    f(p.playlistsToDelete);
    f(p.tracksToRemove);
    f(p.restoresToRekordbox);
    f(p.cuesToRekordbox);
    f(p.conflicts);
}

class Planner
{
public:
    explicit Planner(const EngineUpdateInput &input)
        : in(input)
        , base(input.baseline ? &*input.baseline : nullptr)
    {
    }

    EngineUpdateProposal run()
    {
        out.hasBaseline = base != nullptr;
        out.authorUnknown = authorUnknown();
        out.baselineSequence = base ? base->pdbSequence : 0;
        out.currentSequence = in.currentSequence;
        index();
        planTracks();
        planPlaylists();
        planMembership();
        planMetadata();
        planCues();
        suppressDeclined();
        out.declinedBefore = out.declinedSuppressed.size();
        askWhereAuthorUnknown();
        askWhereSeabassAdded();
        holdWhatIsRefused();
        // Held with the refusal they depend on (kindChanged's cascade).
        std::set<std::string> held(out.declinedSuppressed.begin(), out.declinedSuppressed.end());
        held.insert(heldBack.begin(), heldBack.end());
        out.declinedSuppressed.assign(held.begin(), held.end());
        return std::move(out);
    }

private:
    const EngineUpdateInput &in;
    const RekordboxBaseline *base;
    EngineUpdateProposal out;

    std::vector<Track> engine;  // without streaming rows
    RekordboxBaseline now;      // rekordbox now, in the baseline's shape
    std::map<std::string, const Track *> rByKey;
    std::map<std::string, std::vector<const Track *>> eByKey;
    // Two Engine rows, or two rekordbox tracks (twinKeys): nothing of the
    // file is planned.
    std::set<std::string> duplicateKeys;
    std::set<std::string> twinKeys;
    std::set<std::string> addedKeys;
    // Engine playlist members by Engine path, in Engine's order.
    std::map<std::string, std::vector<std::string>> eMembers;
    std::map<std::string, int> eCount;
    // Engine playlist entries the plan cannot see, by Engine path: streaming
    // tracks and tracks with no key (not on the stick). Not in eMembers.
    std::map<std::string, std::vector<const Track *>> unseenIn;

    struct PlaylistStatus
    {
        bool planMembers = false;
        bool created = false;
        std::string engineNow;  // Engine's path today
        // What a row inside this playlist depends on: its create or
        // rename and its parents'; a conflict's key when it is undecided.
        std::vector<std::string> deps;
        // A folder Engine does not have and no plain row of this plan
        // makes: Engine deleted it, or the DJ left it out (#128).
        bool engineLacks = false;
    };
    std::map<std::uint32_t, PlaylistStatus> status;
    std::vector<std::pair<std::string, std::string>> renamesInOrder;
    int renameTurns = 0;  // PlaylistRename::turn
    std::set<std::string> claimedEnginePaths;
    // rekordbox playlist ids the record knows as another item that this
    // one certainly is not (reusedForAnother): the record's item of the
    // id is planned as deleted under its own key, rekordbox's as created.
    std::set<std::uint32_t> idsReused;
    // rekordbox ids refused because their kind changed (kindChanged), and
    // everything inside them: nothing of them is planned to be written.
    std::set<std::uint32_t> refusedIds;
    // Of those, the ones an answer can make (replacedWithItsFolder), and
    // everything inside them.
    std::map<std::uint32_t, std::string> madeByAnAnswer;  // id: the path of the folder that answer makes
    // The member and order items of a recorded playlist refused with its
    // folder: left out because the refusal they depend on is, so the
    // record keeps them as they were (declinedSuppressed's second kind).
    std::set<std::string> heldBack;
    // Cue items left out of their rows because the user declined them.
    std::set<std::string> cueSuppressed;
    // titlesOf's map: spelled path to titles.
    std::map<std::string, std::vector<std::string>> titlesAt;

    std::string relativeOf(const std::string &filePath) const
    {
        return in.stickRelativeOf ? in.stickRelativeOf(filePath) : filePath;
    }

    std::string keyOf(const Track &track) const
    {
        const std::string relative = relativeOf(track.filePath);
        if (relative.empty()) {
            return {};
        }
        return in.pathKeyOf ? in.pathKeyOf(relative) : relative;
    }

    // Whether export.pdb lists a file the stick does not have whose row
    // pairs with no Engine row (#582): a moved track's old path. Worked out
    // once per plan.
    std::optional<bool> unpairedFileMissing;
    bool listsUnpairedFileNotOnStick()
    {
        if (!unpairedFileMissing) {
            unpairedFileMissing =
                in.fileExists && std::any_of(in.rekordbox.begin(), in.rekordbox.end(), [&](const Track &r) {
                    const std::string relative = relativeOf(r.filePath);
                    return !relative.empty() && !eByKey.count(keyOf(r)) && !in.fileExists(relative);
                });
        }
        return *unpairedFileMissing;
    }

    const Track *engineRow(const std::string &key) const
    {
        const auto it = eByKey.find(key);
        return it != eByKey.end() && it->second.size() == 1 ? it->second.front() : nullptr;
    }

    int countAt(const std::string &path) const
    {
        const auto it = eCount.find(path);
        return it == eCount.end() ? 0 : it->second;
    }

    bool authorUnknown() const { return base && base->authorUnknown; }

    // Who made a change the record does not have (RekordboxBaseline::
    // authorUnknown): never rekordbox alone where nothing says so.
    std::string changer() const
    {
        return authorUnknown() ? std::string("rekordbox or an older Seabass") : std::string("rekordbox");
    }

    std::string since() const
    {
        return " after Seabass last recorded the stick (export " + std::to_string(in.currentSequence)
            + ", recorded at " + std::to_string(base ? base->pdbSequence : 0) + ")";
    }

    std::string pathAfterRenames(std::string path) const
    {
        return domain::pathAfterRenames(std::move(path), renamesInOrder);
    }

    // The titles that spell a path, top level first: rekordbox's, and
    // Engine's for a path rekordbox does not have. A title may hold a "/",
    // so a path is never cut back into titles where these are known
    // (#327). Empty when neither side gave them. A stopgap for #324.
    std::vector<std::string> titlesOf(const std::string &path) const
    {
        const auto it = titlesAt.find(path);
        return it == titlesAt.end() ? std::vector<std::string>() : it->second;
    }

    static std::string joined(const std::vector<std::string> &titles, std::size_t count)
    {
        std::string out;
        for (std::size_t i = 0; i < count && i < titles.size(); ++i) {
            out += (i ? "/" : "") + titles[i];
        }
        return out;
    }

    // The path of the folder holding `path`, and its own title: by the
    // titles where they are known, else cut at the last "/".
    std::string parentOf(const std::string &path) const
    {
        const auto titles = titlesOf(path);
        return titles.empty() ? parentPath(path) : joined(titles, titles.size() - 1);
    }

    std::string leafOf(const std::string &path) const
    {
        const auto titles = titlesOf(path);
        return titles.empty() ? leafName(path) : titles.back();
    }

    void index()
    {
        engine.reserve(in.engine.size());
        for (const auto &track : in.engine) {
            if (track.streamingSource.empty()) {
                engine.push_back(track);
            }
        }
        now = baselineFrom(
            in.rekordbox, in.rekordboxPlaylists, in.currentSequence,
            [&](const std::string &p) { return relativeOf(p); },
            [&](const std::string &p) { return in.pathKeyOf ? in.pathKeyOf(p) : p; });
        for (const auto &track : in.rekordbox) {
            const std::string key = keyOf(track);
            if (!key.empty()) {
                rByKey.emplace(key, &track);  // two rows for one file: the first, as the baseline does
            }
        }

        // Pairing: matchTracks within one stick, then the rekordbox row's
        // key, so a row paired by name still lands on its partner.
        std::map<const Track *, std::string> pairedKey;
        for (const auto &[r, e] : matchTracks(in.rekordbox, engine, MatchScope::OneStick)) {
            const std::string key = keyOf(*r);
            if (!key.empty()) {
                pairedKey.emplace(e, key);
            }
        }
        std::map<const Track *, std::string> keyOfEngineRow;
        for (const auto &track : engine) {
            const auto it = pairedKey.find(&track);
            const std::string key = it != pairedKey.end() ? it->second : keyOf(track);
            if (key.empty()) {
                continue;
            }
            eByKey[key].push_back(&track);
            keyOfEngineRow.emplace(&track, key);
        }
        for (const auto &[key, rows] : eByKey) {
            if (rows.size() > 1) {
                duplicateKeys.insert(key);
            }
        }
        twinKeys = twinTrackKeys(in.rekordbox, [&](const Track &track) { return keyOf(track); });
        duplicateKeys.insert(twinKeys.begin(), twinKeys.end());

        // rekordbox's titles first: a create spells rekordbox's path.
        for (const auto &playlist : in.rekordboxPlaylists) {
            if (!playlist.titles.empty() && joined(playlist.titles, playlist.titles.size()) == playlist.path) {
                titlesAt.emplace(playlist.path, playlist.titles);
            }
        }
        for (const auto &playlist : in.enginePlaylists) {
            if (!playlist.titles.empty() && joined(playlist.titles, playlist.titles.size()) == playlist.path) {
                titlesAt.emplace(playlist.path, playlist.titles);
            }
        }

        // Two entries at one path are ambiguous whatever countAtPath says.
        for (const auto &playlist : in.enginePlaylists) {
            ++eCount[playlist.path];
        }
        for (const auto &playlist : in.enginePlaylists) {
            auto &count = eCount[playlist.path];
            count = std::max(count, playlist.countAtPath);
        }
        for (const auto &track : in.engine) {
            if (!track.streamingSource.empty()) {
                for (const auto &membership : track.playlists) {
                    unseenIn[membership.name].push_back(&track);
                }
            }
        }
        std::map<std::string, std::vector<MemberEntry>> entries;
        std::size_t seen = 0;
        for (const auto &track : engine) {
            const auto it = keyOfEngineRow.find(&track);
            if (it == keyOfEngineRow.end()) {
                for (const auto &membership : track.playlists) {
                    unseenIn[membership.name].push_back(&track);
                }
                continue;
            }
            for (const auto &membership : track.playlists) {
                entries[membership.name].push_back(MemberEntry{membership.position, seen++, it->second});
            }
        }
        for (auto &[path, list] : entries) {
            auto &members = eMembers[path];
            for (auto &key : orderedMembers(std::move(list))) {
                members.push_back(std::move(key));
            }
        }
    }

    // Tracks: presence of each file in R, E and B.
    void planTracks()
    {
        std::set<std::string> keys;
        for (const auto &[key, _] : rByKey) {
            keys.insert(key);
        }
        for (const auto &[key, _] : eByKey) {
            keys.insert(key);
        }
        const std::string engineName = catalogDisplayName("engine");
        for (const auto &key : keys) {
            const auto rIt = rByKey.find(key);
            const Track *r = rIt == rByKey.end() ? nullptr : rIt->second;
            const std::string state = r ? "track:present:" + relativeOf(r->filePath) : "track:absent";
            const std::string itemKeyText = trackItemKey(key);

            // Engine may have no row of these: ahead of the look at its rows.
            if (twinKeys.count(key)) {
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::TwinRekordboxTracks,
                                             "rekordbox lists two tracks here whose file names look the same: only an "
                                             "accent is stored differently. Seabass cannot keep the two apart in "
                                                 + engineName
                                                 + ", so it leaves both as they are, with their ratings, comments, "
                                                   "cues and playlists. To sync the song again, keep only the one that "
                                                   "plays in rekordbox, export again and check that it still plays from "
                                                   "the stick",
                                             state);
                conflict.pathKey = key;
                out.conflicts.push_back(std::move(conflict));
                continue;
            }
            if (duplicateKeys.count(key)) {
                const auto &rows = eByKey.at(key);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::DuplicateEngineRows,
                                             engineName + " lists this file " + std::to_string(rows.size())
                                                 + " times: Clean Up first",
                                             state);
                conflict.pathKey = key;
                // A refusal: no buttons, the reason says what to do.
                out.conflicts.push_back(std::move(conflict));
                continue;
            }
            const Track *e = engineRow(key);
            if (r && e) {
                continue;
            }
            const BaselineTrack *b = base ? base->findTrack(key) : nullptr;

            if (r) {
                if (base && b) {
                    EngineOwnItem kept;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                             engineName
                                                 + " no longer lists this track; rekordbox still does, as it did when "
                                                   "Seabass last recorded the stick",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                    continue;
                }
                TrackToAdd add;
                add.rekordbox = *r;
                // Its cues as the policy says: junk (isJunkCue) is never
                // written onto a stick, as in every cue row (planTrackCues).
                add.rekordbox.cues = withoutJunkCues(r->cues);
                add.stickRelativePath = relativeOf(r->filePath);
                add.pathKey = key;
                if (in.fileExists && !in.fileExists(add.stickRelativePath)) {
                    add.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::FileNotOnStick,
                                            "rekordbox lists this file and the stick does not have it: nothing to add",
                                            state);
                    out.notAdded.push_back(std::move(add));
                    continue;
                }
                if (base) {
                    add.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::RekordboxAdded,
                                            changer() + " added this track" + since(), state);
                } else {
                    add.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::NoBaselineAddition,
                                            "No earlier record of this stick: rekordbox lists this track and "
                                                + engineName + " does not",
                                            state);
                }
                addedKeys.insert(key);
                out.tracksToAdd.push_back(std::move(add));
                continue;
            }

            // Engine lists it, rekordbox does not.
            TrackToRemove remove;
            remove.engine = *e;
            remove.pathKey = key;
            remove.playlistCount = static_cast<int>(e->playlists.size());
            if (base) {
                if (b) {
                    remove.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::RekordboxRemoved,
                                               changer() + " removed this track" + since(), state);
                    // A file moved on the stick and an export that still has
                    // the old path: without both a title and an artist
                    // nothing pairs this row with rekordbox's at the old one
                    // (the matcher's own rule), so it may be that track.
                    // Offered, not ticked.
                    if (!titleArtistKey(*e) && listsUnpairedFileNotOnStick()) {
                        remove.header.checkedByDefault = false;
                        remove.header.reasonText += "; it has no title or no artist and may be a file rekordbox "
                                                    "lists at another path, so it is not ticked";
                    }
                    out.tracksToRemove.push_back(std::move(remove));
                } else {
                    EngineOwnItem kept;
                    kept.engine = *e;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                             engineName + " added this track after Seabass last recorded the stick",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                }
                continue;
            }
            const auto importIt = in.enginePdbImportKey.find(e->sourceId);
            const bool imported = importIt == in.enginePdbImportKey.end() || importIt->second != 0;
            if (imported) {
                remove.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::NoBaselineImportedRow,
                                           "Remove it from " + engineName, state);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::NoBaselineImportedRow,
                                             engineName
                                                 + " imported this track from rekordbox, which no longer lists it; no "
                                                   "earlier record says whether it was removed there",
                                             state);
                conflict.pathKey = key;
                conflict.rekordboxSide = "Remove this track from " + engineName;
                conflict.engineSide = "Keep it in " + engineName;
                conflict.rekordboxChoice.emplace_back(std::move(remove));
                out.conflicts.push_back(std::move(conflict));
            } else {
                EngineOwnItem kept;
                kept.engine = *e;
                kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::NoBaselineEngineOnly,
                                         engineName + "'s own track: no rekordbox import put it there", state);
                out.engineOwnKept.push_back(std::move(kept));
            }
        }
    }

    // Whether rekordbox gave the recorded playlist `b`'s id, under a new
    // path, to another item `r` (#99): rekordbox hands a deleted
    // playlist's id to the next one it makes, so an id alone does not say
    // "renamed". Only where that is certain and both halves are safe is it
    // planned as `b` deleted and `r` created; everywhere else the id
    // pairs them as before, a rename or whatever conflict that raises.
    //
    // Certain: two playlists that each hold tracks and share none, or a
    // playlist and a folder (a rename never turns one into the other). A
    // track the record declines as a member of the old id counts as one
    // of its tracks: the record lacks it only because the DJ declined it,
    // and rekordbox's old playlist may well have held it.
    // Two folders still pair by id: they hold no tracks to tell them by.
    //
    // Safe: the delete is a plain row, nothing the deletes below would
    // turn into a conflict or a refusal (Engine has exactly one item at
    // the old path, of the same kind, and a playlist there holds exactly
    // the recorded tracks, each one Engine row; a folder holds nothing of
    // Engine's). The create is a plain row at a path whose parent Engine
    // already has, so it never waits on a rename staged after it, and a
    // new playlist's every track gets a row of its own.
    //
    // The two are separate items: the create under playlist:<id>, the
    // delete under the plan's own key (reusedPlaylistItemKey), which no
    // record holds. A save records the id as rekordbox's new item (or
    // nothing, the create left out) and the old playlist not at all, so
    // nothing of it can land under the new playlist; left on Engine, it
    // is an Engine-only playlist from then on.
    bool reusedForAnother(const BaselinePlaylist &b, const BaselinePlaylist &r,
                          const std::set<std::string> &rekordboxPaths) const
    {
        return certainlyAnother(b, r) && plainDelete(b, rekordboxPaths) && plainCreate(r);
    }

    // The certain half of reusedForAnother: `b` and `r`, one id under two
    // paths, are two items.
    bool certainlyAnother(const BaselinePlaylist &b, const BaselinePlaylist &r) const
    {
        if (b.folder && r.folder) {
            return false;
        }
        if (b.folder != r.folder) {
            return true;
        }
        const std::set<std::string> before(b.members.begin(), b.members.end());
        if (before.empty() || r.members.empty()) {
            return false;
        }
        for (const auto &key : r.members) {
            if (before.count(key) || declinedMemberOf(b.id, key)) {
                return false;
            }
        }
        return true;
    }

    // The safe half for the old item: its delete is a plain row. A
    // recorded folder Engine's reader gives as a playlist holding nothing
    // is that folder: Engine tells an empty folder from an empty playlist
    // by nothing (#124).
    // With `insideCounts` false, what Engine holds inside the old folder
    // is left out of it (kindChanged's reason).
    bool plainDelete(const BaselinePlaylist &b, const std::set<std::string> &rekordboxPaths,
                     bool insideCounts = true) const
    {
        if (rekordboxPaths.count(b.path) || countAt(b.path) != 1) {
            return false;
        }
        bool engineFolder = false;
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.path == b.path) {
                engineFolder = playlist.folder;
            }
            if (insideCounts && b.folder && isInside(playlist.path, b.path)) {
                return false;  // something of Engine's inside the old folder
            }
        }
        const auto members = eMembers.find(b.path);
        const std::set<std::string> engineSet = members == eMembers.end()
            ? std::set<std::string>()
            : std::set<std::string>(members->second.begin(), members->second.end());
        if (b.folder) {
            return engineFolder || engineSet.empty();
        }
        if (engineFolder) {
            return false;
        }
        const std::set<std::string> before(b.members.begin(), b.members.end());
        if (engineSet != before) {
            return false;
        }
        for (const auto &key : before) {
            if (!engineRow(key) || duplicateKeys.count(key)) {
                return false;
            }
        }
        return true;
    }

    static bool isInside(const std::string &path, const std::string &folder)
    {
        return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/';
    }

    // Whether everything Engine holds inside the recorded folder `b` is a
    // recorded item rekordbox deleted or moved out of `b`, whose delete or
    // move this plan offers.
    bool holdsOnlyWhatRekordboxTookOut(const BaselinePlaylist &b, const std::set<std::string> &rekordboxPaths,
                                       const std::set<std::uint32_t> &rekordboxIds) const
    {
        bool any = false;
        for (const auto &playlist : in.enginePlaylists) {
            if (!isInside(playlist.path, b.path)) {
                continue;
            }
            const BaselinePlaylist *recordedThere = base ? base->findPlaylistByPath(playlist.path) : nullptr;
            if (!recordedThere || rekordboxPaths.count(playlist.path)) {
                return false;
            }
            if (rekordboxIds.count(recordedThere->id)) {
                const BaselinePlaylist *moved = now.findPlaylist(recordedThere->id);
                if (!moved || moved->folder != recordedThere->folder || moved->path == b.path
                    || isInside(moved->path, b.path)) {
                    return false;  // still inside, or not that item any more
                }
            }
            any = true;
        }
        return any;
    }

    // The safe half for the new item: its create is a plain row. With
    // `parentCounts` false, whether Engine has its folder is left out of it
    // (kindChanged's answer that makes the folder with it).
    bool plainCreate(const BaselinePlaylist &r, bool parentCounts = true) const
    {
        const std::string parent = parentOf(r.path);
        if (parentCounts && !parent.empty() && countAt(parent) != 1) {
            return false;
        }
        if (!r.folder) {
            for (const auto &key : r.members) {
                if (!rByKey.count(key) || duplicateKeys.count(key) || (!engineRow(key) && !addedKeys.count(key))) {
                    return false;
                }
            }
        }
        return true;
    }

    // Whether the record declines `pathKey` as a member of playlist `id`.
    bool declinedMemberOf(std::uint32_t id, const std::string &pathKey) const
    {
        return base && base->declined.count(memberItemKey(id, pathKey)) > 0;
    }

    // A decline the record holds for the item of a reused id (playlist,
    // member or order): it was made about the old playlist, and its key
    // and state do not name the playlist, so it must not touch the new
    // item under the id.
    bool declinedForTheOldItem(const std::string &key) const
    {
        if (idsReused.empty()) {
            return false;
        }
        const auto parsed = parseItemKey(key);
        return parsed
            && (parsed->kind == ItemKey::Kind::Playlist || parsed->kind == ItemKey::Kind::Member
                || parsed->kind == ItemKey::Kind::Order)
            && idsReused.count(parsed->playlistId) > 0;
    }

    static std::string playlistState(const BaselinePlaylist *r)
    {
        if (!r) {
            return "playlist:absent";
        }
        return std::string(r->folder ? "folder:" : "list:") + r->path;
    }

    void ambiguous(std::uint32_t id, const std::string &enginePath, const std::string &state)
    {
        const std::string engineName = catalogDisplayName("engine");
        EngineUpdateConflict conflict;
        conflict.header = makeHeader(playlistItemKey(id), false, true, EngineUpdateReason::EnginePathAmbiguous,
                                     engineName + " has " + std::to_string(countAt(enginePath)) + " playlists at "
                                         + quoted(enginePath) + ": rename one in " + engineName + " DJ first",
                                     state);
        // A refusal: no buttons, the reason says what to do.
        out.conflicts.push_back(std::move(conflict));
    }

    // #124: rekordbox gave the id of the recorded item `b` to `r`, of the
    // other kind, and Engine still has `b` at its path, which rekordbox
    // leaves free, but the two cannot be planned as `b` deleted and `r`
    // created (reusedForAnother). Never a rename: a refusal under the id
    // that says why and what to do. The record keeps `b` under the id, so
    // it comes back until Engine's copy is out of the way (then `r` is
    // created alone) or plain. Engine's `b` is accounted for by it. Where
    // only `r`'s folder stands in the way and no save would make it, a
    // conflict the DJ can answer instead (replacedWithItsFolder).
    void kindChanged(const BaselinePlaylist &b, const BaselinePlaylist &r, const std::set<std::string> &rekordboxPaths,
                     const std::set<std::uint32_t> &rekordboxIds, const std::string &state,
                     const std::vector<std::string> &parentDeps)
    {
        const std::string engineName = catalogDisplayName("engine");
        const auto kind = [](const BaselinePlaylist &p) { return std::string(p.folder ? "folder" : "playlist"); };
        const std::string parent = parentOf(r.path);
        const auto parentSt = r.parentId != 0 ? status.find(r.parentId) : status.end();
        const bool parentMadeHere = parentSt != status.end() && parentSt->second.created;
        std::string why;
        if (b.folder && !plainDelete(b, rekordboxPaths) && plainDelete(b, rekordboxPaths, false)
            && holdsOnlyWhatRekordboxTookOut(b, rekordboxPaths, rekordboxIds)) {
            // What keeps it is rekordbox's own deletes and moves, offered
            // here: a save with them ticked clears the way.
            why = engineName + "'s " + quoted(b.path)
                + " still holds what rekordbox moved out of it or deleted from it, offered here, so Seabass does "
                  "not delete the folder yet: save with those ticked, then sync again";
        } else if (!plainDelete(b, rekordboxPaths)) {
            why = engineName + "'s " + quoted(b.path) + " is not as Seabass last recorded it, so Seabass does not "
                  "delete it: delete or rename it in " + engineName + " DJ, then sync again";
        } else if (!parent.empty() && countAt(parent) == 0 && parentMadeHere) {
            why = "its folder " + quoted(parent) + " is not in " + engineName
                + " yet, so Seabass does not replace the one with the other in this save: save the rest, then sync "
                  "again";
        } else if (!parent.empty() && countAt(parent) == 0 && plainCreate(r, false)) {
            // A folder Engine does not have and no plain row of this plan
            // makes (Engine deleted it, or it waits on a conflict): no save
            // makes it on its own, so the DJ decides, the folder with it.
            replacedWithItsFolder(b, r, state, parentDeps);
            return;
        } else if (!parent.empty() && countAt(parent) > 1) {
            why = engineName + " has " + std::to_string(countAt(parent)) + " playlists at " + quoted(parent)
                + ": rename one in " + engineName + " DJ first";
        } else {
            why = "some of its tracks cannot be put into " + engineName
                + ", so Seabass does not make it yet: their own rows say why";
        }
        claimedEnginePaths.insert(b.path);
        EngineUpdateConflict conflict;
        conflict.header = makeHeader(playlistItemKey(r.id), false, true, EngineUpdateReason::BothChanged,
                                     "rekordbox gave the id of the " + kind(b) + " " + quoted(b.path) + " to the new "
                                         + kind(r) + " " + quoted(r.path) + ", so it is no rename; " + why,
                                     state, parentDeps);
        // A refusal: no buttons, the reason says what to do.
        out.conflicts.push_back(std::move(conflict));
    }

    // kindChanged's pair where all that stands in the way is `r`'s folder,
    // which Engine does not have and no plain row of this plan makes: a
    // refusal would come back at every sync. A conflict under the id:
    //   rekordbox's side: `b` deleted (under the plan's own key, so the
    //     page stages it first, as #99's) and `r` created, its folder
    //     with it, and its tracks;
    //   Engine's side: Engine left as it is; the record takes `r`, so `b`
    //     is Engine's own from then on and `r` one Engine does not have.
    // Unanswered, the record keeps `b` under the id, as for the refusal.
    void replacedWithItsFolder(const BaselinePlaylist &b, const BaselinePlaylist &r, const std::string &state,
                               const std::vector<std::string> &parentDeps)
    {
        const std::string engineName = catalogDisplayName("engine");
        const auto kind = [](const BaselinePlaylist &p) { return std::string(p.folder ? "folder" : "playlist"); };
        const std::string parent = parentOf(r.path);
        claimedEnginePaths.insert(b.path);
        madeByAnAnswer.emplace(r.id, r.path);
        EngineUpdateConflict conflict;
        conflict.header = makeHeader(playlistItemKey(r.id), false, true, EngineUpdateReason::BothChanged,
                                     "rekordbox gave the id of the " + kind(b) + " " + quoted(b.path) + " to the new "
                                         + kind(r) + " " + quoted(r.path) + ", so it is no rename; its folder "
                                         + quoted(parent) + " is not in " + engineName
                                         + ", so creating it makes the folder too",
                                     state, parentDeps);
        conflict.rekordboxSide =
            "Delete " + quoted(b.path) + " and create " + quoted(r.path) + " and its folder in " + engineName;
        conflict.engineSide = "Leave " + engineName + " as it is";
        PlaylistDelete del;
        del.pdbId = b.id;
        del.path = b.path;
        del.pathNow = b.path;
        del.folder = b.folder;
        if (const auto members = eMembers.find(b.path); members != eMembers.end()) {
            del.engineMembers = static_cast<int>(members->second.size());
        }
        del.header = makeHeader(reusedPlaylistItemKey(b.id, b.path), true, false, EngineUpdateReason::RekordboxRemoved,
                                "Delete " + quoted(b.path) + " from " + engineName, playlistState(nullptr));
        conflict.rekordboxChoice.emplace_back(std::move(del));
        PlaylistCreate create;
        create.pdbId = r.id;
        create.path = r.path;
        create.titles = titlesOf(r.path);
        create.folder = r.folder;
        create.header = makeHeader(playlistItemKey(r.id), true, false, EngineUpdateReason::RekordboxAdded,
                                   "Create " + quoted(r.path) + " in " + engineName, state, parentDeps);
        conflict.rekordboxChoice.emplace_back(std::move(create));
        if (!r.folder) {
            for (auto &edit : addsInto(r, r.path, {}, parentDeps)) {
                conflict.rekordboxChoice.push_back(std::move(edit));
            }
        }
        out.conflicts.push_back(std::move(conflict));
    }

    // The adds of rekordbox's members of `r` into Engine's `path`, in
    // rekordbox's order, each after the one before it, for a conflict's
    // answer; the members in `skip` (Engine's playlist holds them) stay
    // where they are. A track that cannot go in is left out: its own row
    // says why. The members in `leftOut` are neither added nor placed
    // after (Engine took them out since the record, #125).
    std::vector<EngineUpdateEdit> addsInto(const BaselinePlaylist &r, const std::string &path,
                                           const std::set<std::string> &skip,
                                           const std::vector<std::string> &deps,
                                           const std::set<std::string> &leftOut = {}) const
    {
        std::vector<EngineUpdateEdit> edits;
        std::string after;
        for (const auto &member : firstOccurrences(r.members)) {
            if (!rByKey.count(member) || duplicateKeys.count(member)
                || (!engineRow(member) && !addedKeys.count(member)) || leftOut.count(member)) {
                continue;
            }
            if (!skip.count(member)) {
                MembershipEdit edit;
                edit.kind = MembershipEdit::Kind::Add;
                edit.pdbId = r.id;
                edit.playlistPath = path;
                edit.pathKey = member;
                edit.track = *rByKey.at(member);
                edit.afterPathKey = after;
                std::vector<std::string> memberDeps = deps;
                if (addedKeys.count(member)) {
                    memberDeps.push_back(trackItemKey(member));
                }
                edit.header = makeHeader(memberItemKey(r.id, member), true, false, EngineUpdateReason::RekordboxAdded,
                                         "", "", std::move(memberDeps));
                edits.emplace_back(std::move(edit));
            }
            after = member;
        }
        return edits;
    }

    // Whether the members leave open if rekordbox's `r` is the recorded
    // playlist `b` renamed (#125): one id, two playlists under it, and
    // `r` keeps fewer than half of what rekordbox's `b` held (the record's
    // members and the ones the DJ declined for it). Then a rename would
    // take most of the playlist out of Engine, and a deleted playlist
    // whose id rekordbox gave to a new one reads just the same. Half or
    // more kept reads as the same playlist renamed, its other changes as
    // they come; an empty `b` loses nothing by a rename.
    bool membersUnsure(const BaselinePlaylist &b, const BaselinePlaylist &r) const
    {
        const auto [kept, held] = keptOfHeld(b, r);
        return held > 0 && kept * 2 < held;
    }

    // What membersUnsure counts, for the texts too, so their numbers are
    // the decision's: of the tracks rekordbox's `b` held (the record's
    // members and the ones the DJ declined for it), how many `r` keeps,
    // and how many there were.
    std::pair<std::size_t, std::size_t> keptOfHeld(const BaselinePlaylist &b, const BaselinePlaylist &r) const
    {
        std::set<std::string> held(b.members.begin(), b.members.end());
        if (base && !held.empty()) {
            const std::string prefix = "member:" + std::to_string(b.id) + ":";
            for (const auto &[declinedKey, hash] : base->declined) {
                if (declinedKey.rfind(prefix, 0) == 0) {
                    if (const auto parsed = parseItemKey(declinedKey)) {
                        held.insert(parsed->pathKey);
                    }
                }
            }
        }
        const std::set<std::string> rSet(r.members.begin(), r.members.end());
        std::size_t kept = 0;
        for (const auto &member : held) {
            kept += rSet.count(member);
        }
        return {kept, held.size()};
    }

    // What Engine's copy of the recorded playlist `b` holds beside the
    // record (#125): the DJ's own edits on the player since, and entries
    // the plan cannot place (a file with two Engine rows, a streaming
    // track, a file not on the stick), which no row can move.
    struct EngineCopy
    {
        std::vector<std::string> added;    // members the record lacks, in Engine's order
        std::vector<std::string> tookOut;  // recorded members Engine no longer holds
        std::vector<std::string> twoRows;  // members whose file has two Engine rows
        std::vector<const Track *> unseen;
        // The same tracks as recorded, but moved or doubled on the player.
        bool reordered = false;
        // As recorded entry for entry, every entry one the plan can place (#99's
        // plainDelete): only then can it be deleted and rekordbox's
        // playlist made anew without losing anything only it holds.
        bool exactlyRecorded = false;
    };

    EngineCopy engineCopyOf(const BaselinePlaylist &b) const
    {
        EngineCopy copy;
        std::vector<std::string> entries;  // every entry, in Engine's order, a doubled track twice
        if (const auto it = eMembers.find(b.path); it != eMembers.end()) {
            entries = it->second;
        }
        const std::vector<std::string> em = firstOccurrences(entries);
        const std::set<std::string> eSet(em.begin(), em.end());
        const std::set<std::string> before(b.members.begin(), b.members.end());
        for (const auto &member : em) {
            if (!before.count(member)) {
                copy.added.push_back(member);
            }
            if (duplicateKeys.count(member)) {
                copy.twoRows.push_back(member);
            }
        }
        for (const auto &member : firstOccurrences(b.members)) {
            if (!eSet.count(member)) {
                copy.tookOut.push_back(member);
            }
        }
        if (const auto it = unseenIn.find(b.path); it != unseenIn.end()) {
            copy.unseen = it->second;
        }
        // Entry for entry: a track moved or doubled on the player is an
        // edit of the DJ's too, which a delete would lose.
        copy.reordered = entries != b.members && copy.added.empty() && copy.tookOut.empty();
        copy.exactlyRecorded = entries == b.members && copy.twoRows.empty() && copy.unseen.empty();
        for (const auto &member : before) {
            copy.exactlyRecorded = copy.exactlyRecorded && engineRow(member);
        }
        return copy;
    }

    // The reason of the rename row planned where #125's question has one
    // answer: rekordbox's `r` under the id of the recorded `b`, its tracks
    // not saying it is `b` renamed, but Engine's copy holding what only it
    // can keep (engineCopyOf), so both readings write the same: `b`
    // renamed, rekordbox's changes in, the DJ's own edits kept. Says what
    // happens, what stays, and why nothing is asked.
    std::string keptByTheRenameText(const BaselinePlaylist &b, const BaselinePlaylist &r) const
    {
        const std::string engineName = catalogDisplayName("engine");
        const auto tracks = [](std::size_t n) { return std::to_string(n) + (n == 1 ? " track" : " tracks"); };
        const auto verb = [](std::size_t n, const char *one, const char *many) { return n == 1 ? one : many; };
        const auto nameOf = [](const Track &row) { return row.title.empty() ? row.filename : row.title; };
        const auto named = [&](const std::vector<std::string> &keys, const std::vector<const Track *> &rows = {}) {
            std::vector<std::string> names;
            for (const auto &key : keys) {
                const Track *row = engineRow(key);
                names.push_back(row ? nameOf(*row) : key);
            }
            for (const Track *row : rows) {
                names.push_back(nameOf(*row));
            }
            std::string text;
            for (std::size_t i = 0; i < names.size() && i < 3; ++i) {
                text += (i == 0 ? "" : ", ") + quoted(std::as_const(names[i]));
            }
            if (names.size() > 3) {
                text += " and " + std::to_string(names.size() - 3) + " more";
            }
            return text;
        };
        const EngineCopy copy = engineCopyOf(b);
        const std::set<std::string> rSet(r.members.begin(), r.members.end());
        const auto [kept, held] = keptOfHeld(b, r);
        // What the text names: the DJ's additions rekordbox does not list
        // (one rekordbox lists too is just in both), the removals of tracks
        // rekordbox still lists (the others go either way), and what the
        // plan cannot place that is not among those additions.
        std::vector<std::string> added;
        for (const auto &member : copy.added) {
            if (!rSet.count(member)) {
                added.push_back(member);
            }
        }
        std::vector<std::string> tookOut;
        for (const auto &member : copy.tookOut) {
            if (rSet.count(member)) {
                tookOut.push_back(member);
            }
        }
        std::vector<std::string> unmatched;
        for (const auto &member : copy.twoRows) {
            if (std::find(added.begin(), added.end(), member) == added.end()) {
                unmatched.push_back(member);
            }
        }
        std::string text = "rekordbox gave " + quoted(b.path) + "'s id to " + quoted(r.path) + ", which keeps "
            + std::to_string(kept) + " of its " + tracks(held) + ": " + engineName + "'s " + quoted(b.path)
            + " becomes " + quoted(r.path) + " with rekordbox's tracks, each after the track before it in rekordbox's "
            + "list";
        if (!added.empty()) {
            text += "; the " + tracks(added.size()) + " added on the player (" + named(added) + ") "
                + verb(added.size(), "stays", "stay") + " where " + verb(added.size(), "it is", "they are");
        }
        if (!tookOut.empty()) {
            text += "; the " + tracks(tookOut.size()) + " taken out on the player (" + named(tookOut) + ") "
                + verb(tookOut.size(), "stays out", "stay out");
        }
        if (copy.reordered) {
            text += "; its tracks as moved or doubled on the player stay as they are";
        }
        if (!unmatched.empty() || !copy.unseen.empty()) {
            const std::size_t n = unmatched.size() + copy.unseen.size();
            text += "; the " + tracks(n) + " Seabass cannot match (a file with two " + engineName
                + " rows, a streaming track, or a file not on the stick: " + named(unmatched, copy.unseen) + ") "
                + verb(n, "stays", "stay") + " where " + verb(n, "it is", "they are");
        }
        return text + ". " + quoted(b.path) + " is not deleted, and this is not asked: a delete would lose what only "
            + engineName + "'s copy holds, so either reading comes to this";
    }

    // #125: rekordbox's playlist `r` under the id of the recorded playlist
    // `b`, which Engine has at its recorded path exactly as recorded
    // (engineCopyOf), and the members do not say whether `r` is `b`
    // renamed (membersUnsure). One conflict under the id that names both
    // readings, each answer the whole of it:
    //   rekordbox's side: `b` deleted and `r` a new playlist, created with
    //     its tracks (what the export shows: `b` gone, `r` there);
    //   Engine's side: Engine's playlist kept, renamed to `r` and given
    //     `r`'s tracks (the id's reading).
    // Either way Engine ends holding `r` as rekordbox has it, so the record
    // takes rekordbox's playlist under the id. Where Engine's copy is not
    // exactly as recorded, a delete could lose what only it holds, so both
    // readings would write the same: no question, a rename row of the
    // usual kind instead (keptByTheRenameText). Unanswered, the
    // record keeps `b` whole, its members and their order with it
    // (heldWhileOpen), so the conflict comes back as it is.
    void unsureReuse(const BaselinePlaylist &b, const BaselinePlaylist &r, const std::string &state,
                     const std::vector<std::string> &parentDeps)
    {
        const std::string engineName = catalogDisplayName("engine");
        const std::string key = playlistItemKey(r.id);
        const std::string from = pathAfterRenames(b.path);
        std::vector<std::string> em;
        if (const auto it = eMembers.find(b.path); it != eMembers.end()) {
            em = firstOccurrences(it->second);
        }
        const std::vector<std::string> rm = firstOccurrences(r.members);
        const std::set<std::string> rSet(rm.begin(), rm.end());
        const std::set<std::string> eSet(em.begin(), em.end());
        const std::set<std::string> before(b.members.begin(), b.members.end());
        // The decision's own numbers (membersUnsure).
        const auto [kept, heldCount] = keptOfHeld(b, r);
        const auto tracks = [](std::size_t n) { return std::to_string(n) + (n == 1 ? " track" : " tracks"); };

        EngineUpdateConflict conflict;
        conflict.header = makeHeader(
            key, false, true, EngineUpdateReason::BothChanged,
            "rekordbox gave the id of " + quoted(b.path) + " (" + tracks(heldCount) + ") to " + quoted(r.path) + " ("
                + tracks(rSet.size()) + ", " + std::to_string(kept) + " of them from " + quoted(b.path)
                + "), so Seabass cannot tell: either rekordbox deleted " + quoted(b.path) + " and " + quoted(r.path)
                + " is a new playlist, or " + quoted(b.path) + " was renamed and lost " + tracks(heldCount - kept),
            state, parentDeps);

        // Engine's side: the id's reading. Engine's playlist renamed and
        // rekordbox's changes since the record applied, in one unit under
        // the playlist's key (a cancel never stops between them): a recorded
        // track rekordbox dropped taken out, a new one put in after the
        // track before it in rekordbox's list.
        conflict.engineSide = "Rename " + quoted(from) + " to " + quoted(r.path) + " and give it rekordbox's tracks";
        {
            auto &choice = conflict.engineChoice;
            PlaylistRename rename;
            rename.pdbId = r.id;
            rename.turn = ++renameTurns;
            rename.fromPath = from;
            rename.toPath = r.path;
            rename.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRenamed,
                                       "Rename " + quoted(from) + " to " + quoted(r.path), state, parentDeps);
            choice.emplace_back(std::move(rename));
            for (const auto &member : em) {
                if (rSet.count(member) || !before.count(member) || !rByKey.count(member)
                    || duplicateKeys.count(member)) {
                    continue;  // kept, Engine's own, or one the plan cannot place
                }
                MembershipEdit edit;
                edit.kind = MembershipEdit::Kind::Remove;
                edit.pdbId = r.id;
                edit.playlistPath = r.path;
                edit.pathKey = member;
                if (const Track *row = engineRow(member)) {
                    edit.track = *row;
                }
                edit.header = makeHeader(memberItemKey(r.id, member), true, false,
                                         EngineUpdateReason::RekordboxRemoved, "", "", parentDeps);
                choice.emplace_back(std::move(edit));
            }
            for (auto &edit : addsInto(r, r.path, eSet, parentDeps)) {
                choice.push_back(std::move(edit));
            }
        }

        // rekordbox's side: the old playlist deleted, the new one created
        // with rekordbox's tracks. Safe because Engine's copy is exactly as
        // recorded: nothing of Engine's own for a stop to lose.
        {
            conflict.rekordboxSide = "Delete " + quoted(from) + " and create " + quoted(r.path) + " in " + engineName;
            PlaylistCreate create;
            create.pdbId = r.id;
            create.path = r.path;
            create.titles = titlesOf(r.path);
            create.folder = false;
            create.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxAdded,
                                       "Create " + quoted(r.path) + " in " + engineName, state, parentDeps);
            conflict.rekordboxChoice.emplace_back(std::move(create));
            for (auto &edit : addsInto(r, r.path, {}, parentDeps)) {
                conflict.rekordboxChoice.push_back(std::move(edit));
            }
            // Under the plan's own key, as #99's delete of a reused id's
            // old playlist: the page stages it directly before the create,
            // so no stopped save lands the new playlist beside the old one,
            // and the record of a save that stops between them is #99's.
            PlaylistDelete del;
            del.pdbId = b.id;
            del.path = from;
            del.pathNow = b.path;
            del.folder = false;
            del.engineMembers = static_cast<int>(em.size());
            del.header = makeHeader(reusedPlaylistItemKey(b.id, b.path), true, false,
                                    EngineUpdateReason::RekordboxRemoved, "Delete " + quoted(from) + " from " + engineName,
                                    playlistState(nullptr));
            conflict.rekordboxChoice.emplace_back(std::move(del));
        }

        // A member of rekordbox's list no row can put into Engine (a file
        // with two Engine rows, one Engine does not get): the record keeps
        // it out under the id, as it was, so it is never read as one Engine
        // took out.
        for (const auto &member : rm) {
            if (!rByKey.count(member) || duplicateKeys.count(member)
                || (!engineRow(member) && !addedKeys.count(member))) {
                heldBack.insert(memberItemKey(r.id, member));
            }
        }

        // Open, the record keeps `b` whole: its members and their order.
        // Answered, the answer's rows (all under `key`) are what was
        // applied, and the members advance with them.
        std::set<std::string> held;
        for (const auto &member : b.members) {
            held.insert(memberItemKey(r.id, member));
        }
        for (const auto &member : r.members) {
            held.insert(memberItemKey(r.id, member));
        }
        held.insert(orderItemKey(r.id));
        conflict.heldWhileOpen.assign(held.begin(), held.end());
        out.conflicts.push_back(std::move(conflict));
        claimedEnginePaths.insert(b.path);
    }

    // An Engine-only playlist in the same folder holding nearly the same
    // tracks: maybe this one renamed. Exactly one candidate or none.
    std::optional<std::string> renameGuess(const BaselinePlaylist &r, const std::set<std::string> &rekordboxPaths) const
    {
        if (r.folder || r.members.empty()) {
            return std::nullopt;
        }
        const std::set<std::string> rSet(r.members.begin(), r.members.end());
        std::optional<std::string> found;
        int candidates = 0;
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.folder || rekordboxPaths.count(playlist.path) || claimedEnginePaths.count(playlist.path)
                || countAt(playlist.path) != 1 || parentOf(playlist.path) != parentOf(r.path)) {
                continue;
            }
            const auto it = eMembers.find(playlist.path);
            if (it == eMembers.end()) {
                continue;
            }
            const std::set<std::string> eSet(it->second.begin(), it->second.end());
            std::size_t common = 0;
            for (const auto &key : eSet) {
                common += rSet.count(key);
            }
            // Closely: at least four in five of the larger list.
            if (common > 0 && common * 5 >= std::max(rSet.size(), eSet.size()) * 4) {
                ++candidates;
                found = playlist.path;
            }
        }
        return candidates == 1 ? found : std::nullopt;
    }

    // rekordbox's playlists that share one path (the header's rule): the
    // group in id order, `paired` the one the baseline knew at this path
    // and planned as any other, or nullptr. One conflict for the rest.
    void sharedPath(const std::vector<const BaselinePlaylist *> &group, const BaselinePlaylist *paired,
                    const std::vector<std::string> &parentDeps)
    {
        const std::string engineName = catalogDisplayName("engine");
        const std::string &path = group.front()->path;
        std::vector<const BaselinePlaylist *> rest;
        for (const BaselinePlaylist *p : group) {
            if (p != paired) {
                rest.push_back(p);
            }
        }
        const BaselinePlaylist &first = *rest.front();
        const std::string key = playlistItemKey(first.id);
        // Every list of the group but the paired one, by id: the conflict
        // comes back when any of them changes.
        std::string state = "shared:" + path;
        for (const BaselinePlaylist *p : rest) {
            state += "\n" + std::to_string(p->id) + (p->folder ? ":folder" : ":list");
            for (const auto &member : p->members) {
                state += "\n" + member;
            }
        }
        const auto settle = [&](const std::vector<std::string> &deps) {
            for (const BaselinePlaylist *p : rest) {
                PlaylistStatus st;
                st.deps = deps;
                status[p->id] = st;
            }
        };
        const std::string parent = parentOf(path);
        if (countAt(path) > 1 || (!parent.empty() && countAt(parent) > 1)) {
            const std::string at = countAt(path) > 1 ? path : parent;
            claimedEnginePaths.insert(at);
            ambiguous(first.id, at, state);
            for (const BaselinePlaylist *p : rest) {
                holdPlaylist(p->id);
            }
            settle(parentDeps);
            return;
        }
        // A member renamed onto this path: Engine's playlist at its old
        // path is accounted for by this conflict, not Engine's own.
        if (base) {
            for (const BaselinePlaylist *p : rest) {
                const BaselinePlaylist *b = base->findPlaylist(p->id);
                if (b && b->path != path && countAt(b->path) == 1) {
                    claimedEnginePaths.insert(b->path);
                }
            }
        }

        const bool engineHas = countAt(path) == 1;
        // What Engine's playlist at the path holds, or will once the
        // paired playlist's own rows are applied.
        std::set<std::string> holds;
        if (engineHas) {
            claimedEnginePaths.insert(path);
            if (const auto it = eMembers.find(path); it != eMembers.end()) {
                holds.insert(it->second.begin(), it->second.end());
            }
            if (paired) {
                holds.insert(paired->members.begin(), paired->members.end());
            }
        }
        // The union in rekordbox order, first list first.
        std::vector<std::string> sequence;
        if (paired) {
            sequence = paired->members;
        }
        for (const BaselinePlaylist *p : rest) {
            sequence.insert(sequence.end(), p->members.begin(), p->members.end());
        }
        sequence = firstOccurrences(sequence);

        const std::string count = std::to_string(group.size());
        std::vector<EngineUpdateEdit> choice;
        if (!engineHas) {
            PlaylistCreate create;
            create.pdbId = first.id;
            create.path = path;
            create.titles = titlesOf(path);
            create.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxPathShared,
                                       "Create " + quoted(path) + " in " + engineName + " for all " + count, state,
                                       parentDeps);
            choice.emplace_back(std::move(create));
        }
        std::string anchor;
        for (const auto &member : sequence) {
            if (holds.count(member)) {
                anchor = member;
                continue;
            }
            if (!rByKey.count(member) || duplicateKeys.count(member) || (!engineRow(member) && !addedKeys.count(member))) {
                continue;
            }
            MembershipEdit add;
            add.kind = MembershipEdit::Kind::Add;
            add.pdbId = first.id;
            add.playlistPath = path;
            add.pathKey = member;
            add.track = *rByKey.at(member);
            add.afterPathKey = anchor;
            std::vector<std::string> deps = parentDeps;
            if (addedKeys.count(member)) {
                deps.push_back(trackItemKey(member));
            }
            add.header = makeHeader(memberItemKey(first.id, member), true, false,
                                    EngineUpdateReason::RekordboxPathShared,
                                    "Put it into " + engineName + "'s " + quoted(path), "member:in:after:" + anchor,
                                    std::move(deps));
            choice.emplace_back(std::move(add));
            holds.insert(member);
            anchor = member;
        }

        EngineUpdateConflict conflict;
        conflict.header = makeHeader(key, false, true, EngineUpdateReason::RekordboxPathShared,
                                     "rekordbox has " + count + " playlists spelled " + quoted(leafOf(path))
                                         + " here; " + engineName + " can hold one at this path",
                                     state, parentDeps);
        // Their tracks in rekordbox order, the first list's first: the
        // row's details say which go where.
        if (engineHas) {
            conflict.rekordboxSide = "Add the tracks of all " + count + " of them to " + engineName + "'s "
                + quoted(path);
            conflict.engineSide = "Leave " + engineName + "'s " + quoted(path) + " as it is";
        } else {
            conflict.rekordboxSide = "Create one " + engineName + " playlist " + quoted(path) + " holding all " + count
                + " of them";
            conflict.engineSide = "Leave " + engineName + " without " + quoted(path);
        }
        conflict.rekordboxChoice = std::move(choice);
        out.conflicts.push_back(std::move(conflict));
        settle({key});
    }

    void planPlaylists()
    {
        const std::string engineName = catalogDisplayName("engine");
        std::vector<std::size_t> order(now.playlists.size());
        for (std::size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
        }
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return depth(now.playlists[a].path) < depth(now.playlists[b].path);
        });
        std::set<std::string> rekordboxPaths;
        std::set<std::uint32_t> rekordboxIds;
        for (const auto &playlist : now.playlists) {
            rekordboxPaths.insert(playlist.path);
            rekordboxIds.insert(playlist.id);
        }
        // Paths more than one rekordbox playlist spells, each group in id
        // order, and the member the baseline pairs with Engine's playlist
        // there (sharedPath).
        std::map<std::string, std::vector<const BaselinePlaylist *>> shared;
        for (const auto &playlist : now.playlists) {
            shared[playlist.path].push_back(&playlist);
        }
        std::erase_if(shared, [](const auto &entry) { return entry.second.size() < 2; });
        // Folders hold no members, so a group of folders is one folder:
        // the paired one, or the lowest id, stands for the others.
        std::map<std::string, const BaselinePlaylist *> pairedAt;
        for (auto &[path, group] : shared) {
            std::sort(group.begin(), group.end(),
                      [](const BaselinePlaylist *a, const BaselinePlaylist *b) { return a->id < b->id; });
            if (base && countAt(path) <= 1) {
                for (const BaselinePlaylist *p : group) {
                    const BaselinePlaylist *b = base->findPlaylist(p->id);
                    if (b && b->path == path) {
                        pairedAt[path] = p;
                        break;
                    }
                }
            }
            const bool folders = std::all_of(group.begin(), group.end(), [](const BaselinePlaylist *p) {
                return p->folder;
            });
            if (folders && !pairedAt.count(path)) {
                pairedAt[path] = group.front();
            }
        }
        // The paired one first among its group, so the others can follow it.
        std::map<std::string, std::vector<std::size_t>> slots;
        for (std::size_t slot = 0; slot < order.size(); ++slot) {
            const auto &path = now.playlists[order[slot]].path;
            if (pairedAt.count(path)) {
                slots[path].push_back(slot);
            }
        }
        for (const auto &[path, places] : slots) {
            const BaselinePlaylist *paired = pairedAt.at(path);
            for (const std::size_t slot : places) {
                if (&now.playlists[order[slot]] == paired) {
                    std::swap(order[slot], order[places.front()]);
                    break;
                }
            }
        }
        std::set<std::string> sharedDone;

        for (const std::size_t i : order) {
            const BaselinePlaylist &r = now.playlists[i];
            const std::string key = playlistItemKey(r.id);
            const std::string state = playlistState(&r);
            PlaylistStatus st;
            std::vector<std::string> parentDeps;
            if (r.parentId != 0) {
                const auto parent = status.find(r.parentId);
                if (parent != status.end()) {
                    parentDeps = parent->second.deps;
                }
            }
            st.deps = parentDeps;
            const BaselinePlaylist *b = base ? base->findPlaylist(r.id) : nullptr;

            // Inside a new folder refused above (kindChanged): nothing of
            // it is made in this save, and each item says so. Left as a
            // row that writes nothing, the record keeps it as it was, so
            // it is offered again once the folder is made (#124). A
            // recorded playlist moved in stays whole in the record, its
            // members and their order too, and Engine's copy at its
            // recorded path is accounted for by the refusal.
            if (r.parentId != 0 && refusedIds.count(r.parentId)) {
                if (b && b->path != r.path) {
                    if (countAt(b->path) > 0) {
                        claimedEnginePaths.insert(b->path);
                    }
                    for (const auto &member : b->members) {
                        heldBack.insert(memberItemKey(r.id, member));
                    }
                    for (const auto &member : r.members) {
                        heldBack.insert(memberItemKey(r.id, member));
                    }
                    heldBack.insert(orderItemKey(r.id));
                }
                // Under a folder whose row can be answered by making it
                // (replacedWithItsFolder), however deep: it says what each
                // answer to that row means for it, and points at that row,
                // the one with buttons, not at a refusal in between.
                const auto answerable = madeByAnAnswer.find(r.parentId);
                const std::string what = r.folder ? "folder" : "playlist";
                std::string why;
                if (answerable != madeByAnAnswer.end()) {
                    const std::string folder = answerable->second;
                    madeByAnAnswer.emplace(r.id, folder);
                    why = "this " + what + " waits on the row about " + quoted(folder)
                        + ": answered rekordbox's way, " + quoted(folder)
                        + " is made by that save and this comes at the next sync; answered " + engineName
                        + "'s way, it does not come until " + quoted(folder) + " is in " + engineName;
                } else {
                    why = "Seabass does not make its folder " + quoted(parentOf(r.path))
                        + " in this save (see that row), so not this " + what + " either";
                }
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged, why, state, parentDeps);
                // A refusal: no buttons, the reason says what to do.
                out.conflicts.push_back(std::move(conflict));
                refusedIds.insert(r.id);
                st.deps.push_back(key);
                status[r.id] = st;
                continue;
            }

            if (const auto group = shared.find(r.path); group != shared.end()) {
                const auto pairedIt = pairedAt.find(r.path);
                const BaselinePlaylist *paired = pairedIt == pairedAt.end() ? nullptr : pairedIt->second;
                if (paired != &r) {
                    if (paired && paired->folder && r.folder) {
                        status[r.id] = status[paired->id];
                    } else if (sharedDone.insert(r.path).second) {
                        sharedPath(group->second, paired, parentDeps);
                    }
                    continue;
                }
            }
            if (countAt(r.path) > 1) {
                claimedEnginePaths.insert(r.path);
                ambiguous(r.id, r.path, state);
                status[r.id] = st;
                continue;
            }
            if (countAt(r.path) == 1) {
                claimedEnginePaths.insert(r.path);
                st.planMembers = true;
                st.engineNow = r.path;
                status[r.id] = st;
                continue;
            }
            // An id rekordbox gave to another playlist (#99): not this
            // record's playlist, which the deletes below take.
            if (b && b->path != r.path && reusedForAnother(*b, r, rekordboxPaths)) {
                idsReused.insert(r.id);
                b = nullptr;
            }
            // An id that changed kind, a folder's given to a playlist or
            // the reverse, is never a rename (#124). With nothing of the
            // old item to delete (Engine has nothing at its path, or
            // rekordbox has another item there that takes Engine's), the
            // new one is created like any other; Engine's old item at a
            // path it alone holds, which cannot go plainly with the new
            // one's create, is a refusal that says why.
            if (b && b->path != r.path && b->folder != r.folder) {
                if (countAt(b->path) == 0 || rekordboxPaths.count(b->path)) {
                    idsReused.insert(r.id);
                    b = nullptr;
                } else if (countAt(b->path) == 1) {
                    kindChanged(*b, r, rekordboxPaths, rekordboxIds, state, parentDeps);
                    refusedIds.insert(r.id);
                    st.deps.push_back(key);
                    status[r.id] = st;
                    continue;
                }
            }
            if (b && b->path != r.path && countAt(b->path) > 1) {
                claimedEnginePaths.insert(b->path);
                ambiguous(r.id, b->path, state);
                status[r.id] = st;
                continue;
            }
            // Moved by rekordbox into a folder Engine deleted since the
            // record (#128): Engine refuses a move into a folder it does
            // not have, so a ticked rename would fail the whole save, and
            // making the folder again goes against Engine's delete. A
            // conflict: rekordbox's side makes the folder and moves the
            // playlist in, Engine's leaves it where it is. (A folder that
            // waits on a conflict of its own holds the rename already,
            // through its key.) Its members and order stay as recorded
            // until it has moved, so the sync after plans them as for any
            // playlist. Before #125's question below: whichever reading of
            // a reused id, Engine cannot hold the playlist at its new path
            // until the folder exists again, so that is what is asked.
            if (const auto parentSt = r.parentId != 0 ? status.find(r.parentId) : status.end();
                b && b->path != r.path && countAt(b->path) == 1 && parentSt != status.end()
                && parentSt->second.engineLacks && countAt(parentOf(r.path)) == 0
                && std::find(parentSt->second.deps.begin(), parentSt->second.deps.end(), playlistItemKey(r.parentId))
                       == parentSt->second.deps.end()) {
                const std::string parent = parentOf(r.path);
                const std::string from = pathAfterRenames(b->path);
                const std::string what = r.folder ? "folder" : "playlist";
                claimedEnginePaths.insert(b->path);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                             changer() + " moved this " + what + " from " + quoted(b->path) + " to "
                                                 + quoted(r.path) + ", into " + quoted(parent) + ", which "
                                                 + engineName
                                                 + " deleted since Seabass last recorded the stick; moving it there "
                                                   "makes the folder again",
                                             state, parentDeps);
                conflict.rekordboxSide = "Make " + quoted(parent) + " again and move " + quoted(from) + " into it"
                    + (leafOf(from) != leafOf(r.path) ? " as " + quoted(leafOf(r.path)) : std::string());
                conflict.engineSide = "Leave " + quoted(from) + " where it is in " + engineName;
                PlaylistCreate folder;
                folder.pdbId = r.parentId;
                folder.path = parent;
                folder.titles = titlesOf(parent);
                folder.folder = true;
                folder.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxAdded,
                                           "Create " + quoted(parent) + " in " + engineName, state, parentDeps);
                conflict.rekordboxChoice.emplace_back(std::move(folder));
                PlaylistRename move;
                move.pdbId = r.id;
                move.turn = ++renameTurns;
                move.fromPath = from;
                move.toPath = r.path;
                move.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRenamed,
                                         "Move " + quoted(from) + " to " + quoted(r.path), state, parentDeps);
                conflict.rekordboxChoice.emplace_back(std::move(move));
                out.conflicts.push_back(std::move(conflict));
                for (const auto &member : b->members) {
                    heldBack.insert(memberItemKey(r.id, member));
                }
                for (const auto &member : r.members) {
                    heldBack.insert(memberItemKey(r.id, member));
                }
                heldBack.insert(orderItemKey(r.id));
                st.deps.push_back(key);
                status[r.id] = st;
                continue;
            }
            // A playlist renamed under an id whose members do not say it
            // is the same one (#125): a conflict with both readings, never
            // a rename that empties Engine's playlist on a guess. Asked
            // only where the readings write differently, Engine's copy
            // exactly as recorded; otherwise the rename below, its reason
            // saying why nothing is asked.
            const bool unsureWhich = b && b->path != r.path && countAt(b->path) == 1 && !b->folder && !r.folder
                && (leafOf(b->path) != leafOf(r.path) || b->parentId != r.parentId) && membersUnsure(*b, r);
            if (unsureWhich && engineCopyOf(*b).exactlyRecorded) {
                unsureReuse(*b, r, state, parentDeps);
                st.deps.push_back(key);
                status[r.id] = st;
                continue;
            }
            if (b && b->path != r.path && countAt(b->path) == 1) {
                claimedEnginePaths.insert(b->path);
                st.planMembers = true;
                st.engineNow = b->path;
                const bool ownChange = leafOf(b->path) != leafOf(r.path) || b->parentId != r.parentId;
                if (ownChange) {
                    PlaylistRename rename;
                    rename.pdbId = r.id;
                    rename.turn = ++renameTurns;
                    rename.fromPath = pathAfterRenames(b->path);
                    rename.toPath = r.path;
                    rename.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRenamed,
                                               unsureWhich ? keptByTheRenameText(*b, r)
                                                           : changer() + " renamed this playlist from " + quoted(b->path)
                                                       + " to " + quoted(r.path) + since(),
                                               state, parentDeps);
                    renamesInOrder.emplace_back(rename.fromPath, rename.toPath);
                    out.playlistsToRename.push_back(std::move(rename));
                    st.deps.push_back(key);
                }
                // Otherwise it moves with a renamed parent and needs nothing.
                status[r.id] = st;
                continue;
            }

            PlaylistCreate create;
            create.pdbId = r.id;
            create.path = r.path;
            create.titles = titlesOf(r.path);
            create.folder = r.folder;

            if (b) {
                // Engine has neither its old path nor its new one.
                if (b->path == r.path) {
                    EngineOwnItem kept;
                    kept.playlistPath = r.path;
                    kept.header = makeHeader(key, false, false, EngineUpdateReason::EngineOwn,
                                             engineName
                                                 + " deleted this playlist after Seabass last recorded the stick; "
                                                   "rekordbox still has it",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                    st.engineLacks = true;
                    status[r.id] = st;
                    continue;
                }
                create.header = makeHeader(key, true, false, EngineUpdateReason::BothChanged,
                                           "Create " + quoted(r.path) + " in " + engineName, state, parentDeps);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                             changer() + " renamed this playlist to " + quoted(r.path) + " and "
                                                 + engineName + " no longer has " + quoted(b->path),
                                             state, parentDeps);
                conflict.rekordboxSide = "Create " + quoted(r.path) + " in " + engineName;
                conflict.engineSide = "Leave " + engineName + " without " + quoted(r.path);
                conflict.rekordboxChoice.emplace_back(std::move(create));
                out.conflicts.push_back(std::move(conflict));
                st.deps = {key};
                status[r.id] = st;
                continue;
            }

            if (!base) {
                if (const auto guess = renameGuess(r, rekordboxPaths)) {
                    claimedEnginePaths.insert(*guess);
                    const auto &eSet = eMembers.at(*guess);
                    const std::set<std::string> eKeys(eSet.begin(), eSet.end());
                    std::size_t common = 0;
                    for (const auto &member : std::set<std::string>(r.members.begin(), r.members.end())) {
                        common += eKeys.count(member);
                    }
                    PlaylistRename rename;
                    rename.pdbId = r.id;
                    rename.turn = ++renameTurns;
                    rename.fromPath = pathAfterRenames(*guess);
                    rename.toPath = r.path;
                    rename.header = makeHeader(key, true, false, EngineUpdateReason::NoBaselineRenameGuess,
                                               "Rename " + quoted(*guess) + " to " + quoted(r.path), state, parentDeps);
                    create.header = makeHeader(key, true, false, EngineUpdateReason::NoBaselineRenameGuess,
                                               "Create " + quoted(r.path) + " beside " + quoted(*guess), state,
                                               parentDeps);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(
                        key, false, true, EngineUpdateReason::NoBaselineRenameGuess,
                        "No earlier record of this stick: " + engineName + "'s " + quoted(*guess)
                            + " sits in the same folder and holds " + std::to_string(common) + " of these "
                            + std::to_string(std::set<std::string>(r.members.begin(), r.members.end()).size())
                            + " tracks; rekordbox may have renamed it",
                        state, parentDeps);
                    conflict.rekordboxSide = "Rename " + quoted(*guess) + " to " + quoted(r.path) + " in " + engineName;
                    conflict.engineSide = "Keep " + quoted(*guess) + " and create " + quoted(r.path);
                    conflict.rekordboxChoice.emplace_back(std::move(rename));
                    conflict.engineChoice.emplace_back(std::move(create));
                    // A new playlist gets its tracks with it. The record a
                    // save makes has them all, so left to the next sync they
                    // would read as taken out in Engine (#597).
                    for (auto &edit : addsInto(r, r.path, {}, parentDeps)) {
                        conflict.engineChoice.push_back(std::move(edit));
                    }
                    out.conflicts.push_back(std::move(conflict));
                    // The same for a track Engine's playlist lacks, or one no
                    // row can place: the record keeps it out, and the sync
                    // after the rename offers it. In both by then, it is
                    // taken into the record (adoptAgreed).
                    for (const auto &member : r.members) {
                        if (!eKeys.count(member) || !rByKey.count(member) || duplicateKeys.count(member)) {
                            heldBack.insert(memberItemKey(r.id, member));
                        }
                    }
                    st.deps = {key};
                    status[r.id] = st;
                    continue;
                }
            }

            const std::string parent = parentOf(r.path);
            if (!parent.empty() && countAt(parent) > 1) {
                claimedEnginePaths.insert(parent);
                ambiguous(r.id, parent, state);
                status[r.id] = st;
                continue;
            }
            // Inside a folder Engine does not have and no plain row makes
            // (#128): Engine deleted it, or the DJ answered its conflict
            // "Leave Engine without it". The create would make the folder
            // with it, so it is the DJ's to decide, with its tracks.
            if (const auto parentSt = r.parentId != 0 ? status.find(r.parentId) : status.end();
                parentSt != status.end() && parentSt->second.engineLacks) {
                create.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxAdded,
                                           "Create " + quoted(r.path) + " in " + engineName, state, parentDeps);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                             changer() + " created this " + (r.folder ? "folder" : "playlist")
                                                 + " inside " + quoted(parent) + ", which " + engineName
                                                 + " does not have; creating it makes the folder too",
                                             state, parentDeps);
                conflict.rekordboxSide = "Create " + quoted(r.path) + " and its folder in " + engineName;
                conflict.engineSide = "Leave " + engineName + " without " + quoted(r.path);
                conflict.rekordboxChoice.emplace_back(std::move(create));
                if (!r.folder) {
                    for (auto &edit : addsInto(r, r.path, {}, parentDeps)) {
                        conflict.rekordboxChoice.push_back(std::move(edit));
                    }
                }
                out.conflicts.push_back(std::move(conflict));
                st.deps.push_back(key);
                st.engineLacks = true;
                status[r.id] = st;
                continue;
            }
            if (base) {
                create.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxAdded,
                                           changer() + " created this " + (r.folder ? "folder" : "playlist")
                                               + since(),
                                           state, parentDeps);
            } else {
                create.header = makeHeader(key, true, false, EngineUpdateReason::NoBaselineAddition,
                                           "No earlier record of this stick: rekordbox has this "
                                               + std::string(r.folder ? "folder" : "playlist") + " and " + engineName
                                               + " does not",
                                           state, parentDeps);
            }
            out.playlistsToCreate.push_back(std::move(create));
            st.planMembers = true;
            st.created = true;
            st.deps.push_back(key);
            status[r.id] = st;
        }

        // Deletes: in B, gone from rekordbox, still in Engine. Deepest
        // first, so a folder's playlists go before the folder.
        if (base) {
            std::vector<const BaselinePlaylist *> gone;
            for (const auto &b : base->playlists) {
                if ((!rekordboxIds.count(b.id) || idsReused.count(b.id)) && !rekordboxPaths.count(b.path)
                    && countAt(b.path) > 0) {
                    gone.push_back(&b);
                }
            }
            std::stable_sort(gone.begin(), gone.end(), [](const BaselinePlaylist *a, const BaselinePlaylist *b) {
                return depth(a->path) > depth(b->path);
            });
            const auto below = [](const std::string &path, const std::string &folder) {
                return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0
                    && path[folder.size()] == '/';
            };
            // Engine's delete of a path takes everything below it (#137).
            // What this plan takes out from below a deleted item first, by
            // Engine's path now: the deletes of the items below it (deepest
            // first, so already planned) and the moves of what rekordbox
            // took out of it, each under the keys that row needs. Moved
            // means a row of the item's own (a rename, or a conflict under
            // its key): what it depends on starts as its parent's, and the
            // branches that move nothing (a path rekordbox spells twice,
            // one Engine spells twice or already has) leave it at that.
            std::map<std::string, std::vector<std::string>> takenOutAt;
            for (const auto &p : now.playlists) {
                const BaselinePlaylist *bp = base->findPlaylist(p.id);
                const auto st = status.find(p.id);
                if (bp && !idsReused.count(p.id) && bp->path != p.path && st != status.end()
                    && std::find(st->second.deps.begin(), st->second.deps.end(), playlistItemKey(p.id))
                        != st->second.deps.end()
                    && countAt(bp->path) == 1) {
                    takenOutAt[bp->path] = st->second.deps;
                }
            }
            for (const BaselinePlaylist *b : gone) {
                // An id rekordbox reused: the old item under a key of the
                // plan's own (reusedForAnother).
                const std::string key = idsReused.count(b->id) ? reusedPlaylistItemKey(b->id, b->path)
                                                               : playlistItemKey(b->id);
                const std::string state = playlistState(nullptr);
                claimedEnginePaths.insert(b->path);
                if (countAt(b->path) > 1) {
                    ambiguous(b->id, b->path, state);
                    takenOutAt[b->path] = {playlistItemKey(b->id)};
                    continue;
                }
                // Everything Engine has below it must go first, by a row of
                // this plan the delete then depends on: unticking that row
                // takes the delete with it, and a row waiting on a conflict
                // holds it (#128). What no row takes out (a playlist made on
                // the player, one rekordbox moved out that no row moves) the
                // delete would take along: a refusal that names it.
                std::vector<std::string> deleteDeps;
                std::vector<std::string> leftInside;
                for (const auto &playlist : in.enginePlaylists) {
                    if (!below(playlist.path, b->path)) {
                        continue;
                    }
                    bool takenOut = false;
                    for (std::string at = playlist.path; at != b->path; at = parentPath(at)) {
                        if (const auto taken = takenOutAt.find(at); taken != takenOutAt.end()) {
                            takenOut = true;
                            for (const auto &dep : taken->second) {
                                if (std::find(deleteDeps.begin(), deleteDeps.end(), dep) == deleteDeps.end()) {
                                    deleteDeps.push_back(dep);
                                }
                            }
                            break;
                        }
                    }
                    if (!takenOut && std::find(leftInside.begin(), leftInside.end(), playlist.path) == leftInside.end()) {
                        leftInside.push_back(playlist.path);
                    }
                }
                takenOutAt[b->path] = {key};
                if (!leftInside.empty()) {
                    std::string names;
                    for (const auto &path : leftInside) {
                        names += (names.empty() ? "" : ", ") + quoted(path);
                    }
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(
                        key, false, true, EngineUpdateReason::BothChanged,
                        changer() + " deleted this " + (b->folder ? "folder" : "playlist") + ", and "
                            + engineName + "'s copy holds " + names
                            + ", which this sync does not delete or move out of it; deleting it would take "
                            + (leftInside.size() == 1 ? "that" : "them") + " along. Delete or move "
                            + (leftInside.size() == 1 ? "it" : "them") + " in " + engineName + " DJ first",
                        state);
                    // A refusal: no buttons, the reason says what to do.
                    out.conflicts.push_back(std::move(conflict));
                    continue;
                }
                PlaylistDelete del;
                del.pdbId = b->id;
                del.path = pathAfterRenames(b->path);
                del.pathNow = b->path;
                del.folder = b->folder;
                const auto members = eMembers.find(b->path);
                del.engineMembers = members == eMembers.end() ? 0 : static_cast<int>(members->second.size());
                const std::set<std::string> engineSet = members == eMembers.end()
                    ? std::set<std::string>()
                    : std::set<std::string>(members->second.begin(), members->second.end());
                const std::set<std::string> baseSet(b->members.begin(), b->members.end());
                if (!b->folder && engineSet != baseSet) {
                    del.header = makeHeader(key, true, false, EngineUpdateReason::BothChanged,
                                            "Delete " + quoted(b->path) + " from " + engineName, state, deleteDeps);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                                 changer() + " deleted this playlist and " + engineName
                                                     + "'s copy changed since Seabass last recorded the stick",
                                                 state, deleteDeps);
                    conflict.rekordboxSide = "Delete " + quoted(b->path) + " from " + engineName;
                    conflict.engineSide = "Keep " + quoted(b->path) + " in " + engineName;
                    conflict.rekordboxChoice.emplace_back(std::move(del));
                    out.conflicts.push_back(std::move(conflict));
                    continue;
                }
                del.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRemoved,
                                        changer() + " deleted this " + (b->folder ? "folder" : "playlist")
                                            + since()
                                            + (deleteDeps.empty() ? std::string()
                                                                  : "; what it holds is deleted or moved out first, "
                                                                    "and leaving one of those out keeps it"),
                                        state, deleteDeps);
                out.playlistsToDelete.push_back(std::move(del));
            }
        }

        // Engine's own playlists: no rekordbox playlist accounts for them.
        std::set<std::string> listed;
        for (const auto &playlist : in.enginePlaylists) {
            if (claimedEnginePaths.count(playlist.path) || !listed.insert(playlist.path).second) {
                continue;
            }
            EngineOwnItem kept;
            kept.playlistPath = playlist.path;
            kept.engineOnlyPlaylist = true;
            kept.folder = playlist.folder;
            if (const auto members = eMembers.find(playlist.path); members != eMembers.end()) {
                kept.trackCount = static_cast<int>(members->second.size());
            }
            // No key: rekordbox has no id for a playlist it never had.
            kept.header = makeHeader({}, false, false,
                                     base ? EngineUpdateReason::EngineOwn : EngineUpdateReason::NoBaselineEngineOnly,
                                     engineName + "'s own " + (playlist.folder ? "folder" : "playlist")
                                         + ": rekordbox has nothing at this path",
                                     "playlist:absent");
            out.engineOwnKept.push_back(std::move(kept));
        }
    }

    // Membership: a three-way merge of each playlist's member set, then of
    // the order of the members both sides keep.
    void planMembership()
    {
        const std::string engineName = catalogDisplayName("engine");
        for (const auto &r : now.playlists) {
            const auto stIt = status.find(r.id);
            if (r.folder || stIt == status.end() || !stIt->second.planMembers) {
                continue;
            }
            const PlaylistStatus &st = stIt->second;
            const std::string &path = r.path;
            const std::vector<std::string> rm = firstOccurrences(r.members);
            std::vector<std::string> em;
            if (!st.created) {
                const auto it = eMembers.find(st.engineNow);
                if (it != eMembers.end()) {
                    em = firstOccurrences(it->second);
                }
            }
            const BaselinePlaylist *bp = base && !idsReused.count(r.id) ? base->findPlaylist(r.id) : nullptr;
            const std::set<std::string> rSet(rm.begin(), rm.end());
            const std::set<std::string> eSet(em.begin(), em.end());
            std::set<std::string> bSet;
            if (bp) {
                bSet.insert(bp->members.begin(), bp->members.end());
            }

            // rekordbox's state of a member: in or out, and after which.
            const auto memberState = [&](const std::string &key) {
                const auto it = std::find(r.members.begin(), r.members.end(), key);
                if (it == r.members.end()) {
                    return std::string("member:out");
                }
                return "member:in:after:" + (it == r.members.begin() ? std::string() : *(it - 1));
            };
            const auto eligible = [&](const std::string &key) {
                return rByKey.count(key) && !duplicateKeys.count(key);
            };
            const auto removeEdit = [&](const std::string &key, const std::string &headerKey) {
                MembershipEdit edit;
                edit.kind = MembershipEdit::Kind::Remove;
                edit.pdbId = r.id;
                edit.playlistPath = path;
                edit.pathKey = key;
                if (const Track *row = engineRow(key)) {
                    edit.track = *row;
                }
                edit.header.key = headerKey;
                edit.header.dependsOn = st.deps;
                return edit;
            };
            const auto addEdit = [&](const std::string &key, const std::string &after) {
                MembershipEdit edit;
                edit.kind = MembershipEdit::Kind::Add;
                edit.pdbId = r.id;
                edit.playlistPath = path;
                edit.pathKey = key;
                edit.track = *rByKey.at(key);
                edit.afterPathKey = after;
                edit.header.key = memberItemKey(r.id, key);
                edit.header.dependsOn = st.deps;
                if (addedKeys.count(key)) {
                    edit.header.dependsOn.push_back(trackItemKey(key));
                }
                return edit;
            };
            const auto finish = [&](MembershipEdit &edit, bool checked, EngineUpdateReason reason, std::string text,
                                    const std::string &stateKey) {
                auto deps = std::move(edit.header.dependsOn);
                edit.header = makeHeader(edit.header.key, checked, false, reason, std::move(text),
                                         memberState(stateKey), std::move(deps));
            };

            std::vector<MembershipEdit> removes;
            std::vector<MembershipEdit> adds;

            // Members only Engine's copy holds, of tracks rekordbox lists.
            for (const auto &key : em) {
                if (!eligible(key) || rSet.count(key)) {
                    if (duplicateKeys.count(key) && !rSet.count(key) && bSet.count(key)) {
                        heldBack.insert(memberItemKey(r.id, key));
                    }
                    continue;
                }
                const std::string itemKeyText = memberItemKey(r.id, key);
                if (bp && bSet.count(key)) {
                    auto edit = removeEdit(key, itemKeyText);
                    finish(edit, true, EngineUpdateReason::RekordboxRemoved,
                           changer() + " took this track out of " + quoted(path) + since(), key);
                    removes.push_back(std::move(edit));
                } else if (bp) {
                    EngineOwnItem kept;
                    if (const Track *row = engineRow(key)) {
                        kept.engine = *row;
                    }
                    kept.playlistPath = path;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                             engineName + " added this track to " + quoted(path)
                                                 + " after Seabass last recorded the stick",
                                             memberState(key));
                    out.engineOwnKept.push_back(std::move(kept));
                } else {
                    auto edit = removeEdit(key, itemKeyText);
                    finish(edit, true, EngineUpdateReason::NoBaselineEngineMember,
                           "Take it out of " + engineName + "'s " + quoted(path), key);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::NoBaselineEngineMember,
                                                 engineName + "'s " + quoted(path)
                                                     + " holds this track and rekordbox's does not; no earlier "
                                                       "record says which side changed it",
                                                 memberState(key), st.deps);
                    conflict.pathKey = key;
                    conflict.rekordboxSide = "Take it out of " + quoted(path) + " in " + engineName;
                    conflict.engineSide = "Keep it in " + quoted(path);
                    conflict.rekordboxChoice.emplace_back(std::move(edit));
                    out.conflicts.push_back(std::move(conflict));
                }
            }

            // Members only rekordbox's copy holds.
            std::set<std::string> addSet;
            for (const auto &key : rm) {
                if (!eligible(key) || eSet.count(key)) {
                    if (!eligible(key) && !eSet.count(key)) {
                        heldBack.insert(memberItemKey(r.id, key));
                    }
                    continue;
                }
                // A track Engine neither lists nor gets: its own row says why.
                if (!engineRow(key) && !addedKeys.count(key)) {
                    heldBack.insert(memberItemKey(r.id, key));
                    continue;
                }
                if (bp && bSet.count(key)) {
                    EngineOwnItem kept;
                    if (const Track *row = engineRow(key)) {
                        kept.engine = *row;
                    }
                    kept.playlistPath = path;
                    kept.header = makeHeader(memberItemKey(r.id, key), false, false, EngineUpdateReason::EngineOwn,
                                             engineName + " took this track out of " + quoted(path)
                                                 + " after Seabass last recorded the stick",
                                             memberState(key));
                    out.engineOwnKept.push_back(std::move(kept));
                    continue;
                }
                addSet.insert(key);
            }

            // The order of the members both keep.
            std::set<std::string> common;
            for (const auto &key : rm) {
                if (eSet.count(key) && !duplicateKeys.count(key)) {
                    common.insert(key);
                }
            }
            const std::vector<std::string> rc = keepOnly(rm, common);
            const std::vector<std::string> ec = keepOnly(em, common);
            std::set<std::string> moved;
            // Who decides the order: rekordbox alone changed it since the
            // record (each move its own item, "rekordbox moved"), or
            // nothing recorded says (no record of those members, both
            // sides changed it, no record at all). Then the order is
            // rekordbox's to decide, never a conflict: Engine takes it,
            // every move under the playlist's order item.
            bool wholeOrder = false;
            EngineUpdateReason orderReason = EngineUpdateReason::RekordboxMoved;
            // Seabass changed the order and rekordbox never took that over
            // (#571): it still has the earlier one, or by now one of its
            // own. Asked, never ticked.
            std::optional<ReorderedHere> orderOfBefore;
            bool earlierOrder = true;
            if (rc != ec) {
                const std::set<std::string> kept = longestCommonOrder(ec, rc);
                for (const auto &key : rc) {
                    if (!kept.count(key)) {
                        moved.insert(key);
                    }
                }
                if (bp) {
                    std::set<std::string> inAll;
                    for (const auto &key : common) {
                        if (bSet.count(key)) {
                            inAll.insert(key);
                        }
                    }
                    const auto rb = keepOnly(rc, inAll);
                    const auto eb = keepOnly(ec, inAll);
                    const auto bb = keepOnly(firstOccurrences(bp->members), inAll);
                    if (rb != bb) {
                        orderOfBefore = reorderedHere(*base, r.id);
                        earlierOrder = orderOfBefore && hasOrderOfBefore(*orderOfBefore, rm, bp->members);
                        if (orderOfBefore && !earlierOrder && orderOfBefore->pdbSequence == in.currentSequence) {
                            orderOfBefore.reset();  // Seabass's own order, which the record has yet to take
                        } else if (orderOfBefore) {
                            orderOfBefore = orderAskedAbout(*orderOfBefore, rm, bp->members);
                        }
                    }
                    if (orderOfBefore) {
                        wholeOrder = true;
                        orderReason = EngineUpdateReason::BothChanged;
                    } else if (eb == bb && rb != bb && authorUnknown()) {
                        // One question for the playlist, not one a track.
                        wholeOrder = true;
                    } else if (eb == bb && rb != bb) {
                        // rekordbox's change: each move its own item.
                    } else if (rb == bb && eb != bb) {
                        EngineOwnItem keptRow;
                        keptRow.playlistPath = path;
                        keptRow.header = makeHeader(orderItemKey(r.id), false, false, EngineUpdateReason::EngineOwn,
                                                    engineName + " changed the order of " + quoted(path)
                                                        + " after Seabass last recorded the stick",
                                                    playlistState(&r));
                        out.engineOwnKept.push_back(std::move(keptRow));
                        moved.clear();
                    } else {
                        // Equal to the record on both sides: only members
                        // the record lacks are out of place. Different on
                        // both: both changed it.
                        wholeOrder = true;
                        orderReason = rb == bb ? EngineUpdateReason::NoBaselineOrder : EngineUpdateReason::BothChanged;
                    }
                } else {
                    wholeOrder = true;
                    orderReason = EngineUpdateReason::NoBaselineOrder;
                }
            }
            const std::string orderText =
                wholeOrder ? describeOrderDifference(rm, em, rc, ec, moved, engineName) : std::string();
            // The playlist's order, as rekordbox has it: the order item's
            // state, so a declined order stays out until rekordbox's moves.
            std::string orderState = "order:";
            if (orderOfBefore) {
                orderState = reorderedHereState(*orderOfBefore);
            } else if (wholeOrder) {
                for (const auto &key : rm) {
                    orderState += key + '\n';
                }
            }

            // A copy of the same song Engine's playlist holds in place of
            // one rekordbox's adds, of a file rekordbox does not list at
            // all: it goes out as the other goes in (alignTo's swap).
            std::set<std::string> swapped;
            for (const auto &key : rm) {
                if (!addSet.count(key)) {
                    continue;
                }
                for (const auto &other : em) {
                    const Track *row = engineRow(other);
                    if (!row || rByKey.count(other) || swapped.count(other) || !sameSong(*row, *rByKey.at(key))) {
                        continue;
                    }
                    swapped.insert(other);
                    auto edit = removeEdit(other, memberItemKey(r.id, key));
                    if (addedKeys.count(key)) {
                        edit.header.dependsOn.push_back(trackItemKey(key));
                    }
                    finish(edit, true, EngineUpdateReason::SameSongCopy,
                           "Another copy of this song in " + engineName + "'s " + quoted(path)
                               + " makes room for rekordbox's",
                           key);
                    removes.push_back(std::move(edit));
                    break;
                }
            }

            // Adds and moves in rekordbox's order, each after the member
            // before it that Engine's copy will hold. A move is a remove
            // and an add; the save stages the removes first.
            std::string anchor;
            for (const auto &key : rm) {
                const bool isMove = moved.count(key) > 0;
                if (isMove || addSet.count(key)) {
                    auto add = addEdit(key, anchor);
                    if (!isMove) {
                        const bool known = bp || (base && st.created);
                        finish(add, true, known ? EngineUpdateReason::RekordboxAdded : EngineUpdateReason::NoBaselineAddition,
                               known ? changer() + " added this track to " + quoted(path) + since()
                                     : "No earlier record of this playlist: rekordbox's " + quoted(path)
                                         + " holds this track and " + engineName + "'s does not",
                               key);
                        adds.push_back(std::move(add));
                    } else if (!wholeOrder) {
                        auto remove = removeEdit(key, memberItemKey(r.id, key));
                        const std::string text = changer() + " moved this track within " + quoted(path) + since();
                        finish(remove, true, orderReason, text, key);
                        finish(add, true, orderReason, text, key);
                        removes.push_back(std::move(remove));
                        adds.push_back(std::move(add));
                    } else {
                        // One item, the playlist's order: every move goes
                        // with it, ticked or not.
                        auto remove = removeEdit(key, orderItemKey(r.id));
                        add.header.key = orderItemKey(r.id);
                        for (auto *edit : {&remove, &add}) {
                            auto deps = std::move(edit->header.dependsOn);
                            edit->header = makeHeader(edit->header.key, true, false, orderReason, orderText, orderState,
                                                      std::move(deps));
                        }
                        removes.push_back(std::move(remove));
                        adds.push_back(std::move(add));
                    }
                    anchor = key;
                } else if (eSet.count(key)) {
                    anchor = key;
                }
            }
            EngineUpdateConflict question;
            for (auto *edits : {&removes, &adds}) {
                for (auto &edit : *edits) {
                    if (orderOfBefore && edit.header.key == orderItemKey(r.id)) {
                        question.rekordboxChoice.emplace_back(std::move(edit));
                    } else {
                        out.membership.push_back(std::move(edit));
                    }
                }
            }
            if (!question.rekordboxChoice.empty()) {
                question.header = makeHeader(orderItemKey(r.id), false, true, orderReason,
                                             earlierOrder ? "Seabass changed the order of " + quoted(path)
                                                     + "; rekordbox still has its earlier order"
                                                          : "The order of " + quoted(path)
                                                     + " was changed in Seabass and in rekordbox",
                                             orderState, st.deps);
                question.rekordboxSide = "Give " + quoted(path) + " rekordbox's order in " + engineName;
                question.engineSide = "Keep " + engineName + "'s order of " + quoted(path);
                question.keepDeclines = true;
                out.conflicts.push_back(std::move(question));
            }
        }
    }

    // The record keeps a playlist's members and order under this id.
    void holdPlaylist(std::uint32_t id)
    {
        for (const BaselinePlaylist *list : {base ? base->findPlaylist(id) : nullptr, now.findPlaylist(id)}) {
            for (const auto &member : list ? list->members : std::vector<std::string>()) {
                heldBack.insert(memberItemKey(id, member));
            }
        }
        heldBack.insert(orderItemKey(id));
    }

    // A refusal names the playlist or the file, and nothing of what is in
    // it: rekordbox's changes there would go into the record with the next
    // save of the page as if they were synced, and never be offered (#457).
    void holdWhatIsRefused()
    {
        for (const auto &conflict : out.conflicts) {
            const auto item = parseItemKey(conflict.header.key);
            if (!item || !conflict.rekordboxChoice.empty() || !conflict.engineChoice.empty()) {
                continue;
            }
            if (item->kind == ItemKey::Kind::Playlist) {
                holdPlaylist(item->playlistId);
            } else if (item->kind == ItemKey::Kind::Track) {
                heldBack.insert(ratingItemKey(item->pathKey));
                heldBack.insert(commentItemKey(item->pathKey));
                if (const BaselineTrack *b = base ? base->findTrack(item->pathKey) : nullptr) {
                    for (const auto &cue : b->cues) {
                        heldBack.insert(cueItemKey(item->pathKey, cue.cue));
                    }
                }
                if (const auto r = rByKey.find(item->pathKey); r != rByKey.end()) {
                    for (const auto &cue : r->second->cues) {
                        heldBack.insert(cueItemKey(item->pathKey, cue));
                    }
                }
            }
        }
    }

    // A record that cannot say who changed something (authorUnknown): what
    // takes something out of Engine, renames it there or puts its order
    // back becomes a question, last of all, so the rows it is made from are
    // the ones the plan would have ticked. An older Seabass may have made
    // the change in both libraries, and the DJ changed Engine's since; a
    // tick would undo that. What only adds stays ticked: a wrong guess
    // there loses nothing.
    void askWhereAuthorUnknown()
    {
        if (!authorUnknown()) {
            return;
        }
        const std::string engineName = catalogDisplayName("engine");
        const auto ask = [&](EngineUpdateItemHeader header, const std::string &pathKey, std::string rekordboxSide,
                             std::string engineSide, std::vector<EngineUpdateEdit> choice) {
            EngineUpdateConflict conflict;
            conflict.header = std::move(header);
            conflict.header.checkedByDefault = false;
            conflict.header.conflict = true;
            conflict.header.reason = EngineUpdateReason::OriginUnknown;
            conflict.pathKey = pathKey;
            conflict.rekordboxSide = std::move(rekordboxSide);
            conflict.engineSide = std::move(engineSide);
            conflict.rekordboxChoice = std::move(choice);
            out.conflicts.push_back(std::move(conflict));
        };
        for (auto &rename : out.playlistsToRename) {
            const std::string from = quoted(std::as_const(rename.fromPath));
            const std::string to = quoted(std::as_const(rename.toPath));
            const auto header = rename.header;
            ask(header, {}, "Rename " + from + " to " + to + " in " + engineName, "Keep " + from + " in " + engineName,
                {std::move(rename)});
        }
        out.playlistsToRename.clear();
        for (auto &del : out.playlistsToDelete) {
            const std::string path = quoted(std::as_const(del.path));
            const auto header = del.header;
            ask(header, {}, "Delete " + path + " from " + engineName, "Keep " + path + " in " + engineName,
                {std::move(del)});
        }
        out.playlistsToDelete.clear();
        for (auto &remove : out.tracksToRemove) {
            const auto header = remove.header;
            const std::string key = remove.pathKey;
            ask(header, key, "Remove this track from " + engineName, "Keep it in " + engineName, {std::move(remove)});
        }
        out.tracksToRemove.clear();

        std::vector<MembershipEdit> stay;
        std::map<std::string, std::vector<EngineUpdateEdit>> orders;  // by the order item's key
        std::vector<MembershipEdit> firstOfOrder;
        for (auto &edit : out.membership) {
            const auto item = parseItemKey(edit.header.key);
            const std::string path = quoted(std::as_const(edit.playlistPath));
            if (item && item->kind == ItemKey::Kind::Order) {
                auto &moves = orders[edit.header.key];
                if (moves.empty()) {
                    firstOfOrder.push_back(edit);
                }
                moves.emplace_back(std::move(edit));
            } else if (edit.header.reason == EngineUpdateReason::RekordboxRemoved) {
                const auto header = edit.header;
                const std::string key = edit.pathKey;
                ask(header, key, "Take it out of " + path + " in " + engineName, "Keep it in " + path,
                    {std::move(edit)});
            } else {
                stay.push_back(std::move(edit));
            }
        }
        for (const auto &first : firstOfOrder) {
            const std::string path = quoted(first.playlistPath);
            ask(first.header, {}, "Give " + path + " rekordbox's order in " + engineName,
                "Keep " + engineName + "'s order of " + path, std::move(orders[first.header.key]));
        }
        out.membership = std::move(stay);
    }

    // What would take out of Engine a track, playlist or playlist entry
    // that Seabass put there, or that nothing says rekordbox did (#559),
    // becomes a question: rekordbox's export does not have what Seabass
    // added, and a tick would take Seabass's own work back out. Only what
    // the record says is rekordbox's stays ticked, and a record that does
    // not mark Seabass's additions says that of nothing. After
    // askWhereAuthorUnknown, which already asks all of it.
    void askWhereSeabassAdded()
    {
        if (!base || authorUnknown()) {
            return;
        }
        const ItemOrigins origins(*base);  // each playlist's line read once, not once an entry
        const auto originOf = [&](const std::string &key) {
            return base->marksOwnAdditions ? origins.of(key) : ItemOrigin::Unknown;
        };
        const std::string engineName = catalogDisplayName("engine");
        const auto ask = [&](EngineUpdateItemHeader header, const std::string &pathKey, std::string text,
                             std::string rekordboxSide, std::string engineSide, std::vector<EngineUpdateEdit> choice,
                             std::vector<std::string> held) {
            EngineUpdateConflict conflict;
            conflict.header = std::move(header);
            conflict.header.checkedByDefault = false;
            conflict.header.conflict = true;
            conflict.header.reason = EngineUpdateReason::OriginUnknown;
            conflict.header.reasonText = std::move(text);
            conflict.pathKey = pathKey;
            conflict.rekordboxSide = std::move(rekordboxSide);
            conflict.engineSide = std::move(engineSide);
            conflict.rekordboxChoice = std::move(choice);
            conflict.heldWhileOpen = std::move(held);
            out.conflicts.push_back(std::move(conflict));
        };

        // The playlists Seabass made, or put a track into, by the track's
        // key: a removal rekordbox made takes those entries along in Engine.
        std::map<std::string, std::vector<std::string>> seabassListsOf;
        if (base->marksOwnAdditions) {
            for (const BaselinePlaylist &playlist : base->playlists) {
                if (playlist.folder) {
                    continue;
                }
                const bool mine = origins.of(playlistItemKey(playlist.id)) == ItemOrigin::Seabass;
                std::set<std::string> seen;
                for (const auto &member : playlist.members) {
                    if (seen.insert(member).second
                        && (mine || origins.of(memberItemKey(playlist.id, member)) == ItemOrigin::Seabass)) {
                        seabassListsOf[member].push_back(playlist.path);
                    }
                }
            }
        }
        std::vector<TrackToRemove> tracks;
        for (auto &remove : out.tracksToRemove) {
            const ItemOrigin origin = originOf(remove.header.key);
            if (origin == ItemOrigin::Rekordbox) {
                // Removed in rekordbox, but in a playlist of Seabass's: on
                // offer, not ticked, and said (FMI, #559 review round 2).
                if (const auto lists = seabassListsOf.find(remove.pathKey); lists != seabassListsOf.end()) {
                    std::string names;
                    for (std::size_t i = 0; i < lists->second.size(); ++i) {
                        names += (i == 0 ? "" : i + 1 == lists->second.size() ? " and " : ", ")
                            + quoted(std::as_const(lists->second[i]));
                    }
                    remove.header.checkedByDefault = false;
                    remove.header.reasonText += std::string("; also in your playlist")
                        + (lists->second.size() == 1 ? " " : "s ") + names + ", so it is not ticked";
                }
                tracks.push_back(std::move(remove));
                continue;
            }
            const auto header = remove.header;
            const std::string key = remove.pathKey;
            ask(header, key,
                origin == ItemOrigin::Seabass ? "Seabass added this track; rekordbox doesn't have it."
                                              : "rekordbox no longer has this track. Seabass can't tell whether it "
                                                "was removed in rekordbox or added in Seabass.",
                "Remove this track from " + engineName, "Keep it in " + engineName, {std::move(remove)}, {});
        }
        out.tracksToRemove = std::move(tracks);

        // A delete goes by the record's playlist of the id, also under the
        // plan's reused: key (#99), and takes the entries the record has
        // in it along: one that Seabass added, or that nothing says the
        // maker of, makes the delete a question too, with how many.
        std::vector<PlaylistDelete> deletes;
        for (auto &del : out.playlistsToDelete) {
            const ItemOrigin origin = originOf(playlistItemKey(del.pdbId));
            std::size_t seabassEntries = 0;
            std::size_t unknownEntries = 0;
            if (const BaselinePlaylist *recorded = base->findPlaylist(del.pdbId); recorded && !del.folder) {
                std::set<std::string> seen;
                for (const auto &member : recorded->members) {
                    if (!seen.insert(member).second) {
                        continue;
                    }
                    const ItemOrigin entry = originOf(memberItemKey(del.pdbId, member));
                    seabassEntries += entry == ItemOrigin::Seabass ? 1 : 0;
                    unknownEntries += entry == ItemOrigin::Unknown ? 1 : 0;
                }
            }
            if (origin == ItemOrigin::Rekordbox && seabassEntries == 0 && unknownEntries == 0) {
                deletes.push_back(std::move(del));
                continue;
            }
            const std::string what = del.folder ? "folder" : "playlist";
            const std::string path = quoted(std::as_const(del.path));
            const auto header = del.header;
            std::string text;
            if (origin == ItemOrigin::Seabass) {
                text = "Seabass added this " + what + "; rekordbox doesn't have it.";
            } else if (origin == ItemOrigin::Unknown) {
                text = "rekordbox no longer has this " + what
                    + ". Seabass can't tell whether it was removed in rekordbox or made in Seabass.";
            } else if (unknownEntries == 0) {
                text = "rekordbox no longer has this playlist, and Seabass added " + std::to_string(seabassEntries)
                    + " of the tracks in it.";
            } else if (seabassEntries == 0) {
                text = "rekordbox no longer has this playlist, and Seabass can't tell whether "
                    + std::to_string(unknownEntries) + " of the tracks in it were put there in rekordbox or in Seabass.";
            } else {
                text = "rekordbox no longer has this playlist, and Seabass added " + std::to_string(seabassEntries)
                    + " of the tracks in it and can't tell who put " + std::to_string(unknownEntries) + " more there.";
            }
            ask(header, {}, std::move(text), "Delete " + path + " from " + engineName,
                "Keep " + path + " in " + engineName, {std::move(del)}, {});
        }
        out.playlistsToDelete = std::move(deletes);

        // Entries nothing says the maker of are one question a playlist:
        // its answer goes for all of them, so it names how many and the
        // first few.
        std::vector<MembershipEdit> stay;
        std::map<std::uint32_t, std::vector<MembershipEdit>> unknown;
        std::vector<std::uint32_t> unknownOrder;
        for (auto &edit : out.membership) {
            const auto item = parseItemKey(edit.header.key);
            const ItemOrigin origin = item && item->kind == ItemKey::Kind::Member
                    && edit.kind == MembershipEdit::Kind::Remove && edit.header.reason == EngineUpdateReason::RekordboxRemoved
                ? originOf(edit.header.key)
                : ItemOrigin::Rekordbox;
            if (origin == ItemOrigin::Rekordbox) {
                stay.push_back(std::move(edit));
            } else if (origin == ItemOrigin::Unknown) {
                auto &group = unknown[item->playlistId];
                if (group.empty()) {
                    unknownOrder.push_back(item->playlistId);
                }
                group.push_back(std::move(edit));
            } else {
                const std::string path = quoted(std::as_const(edit.playlistPath));
                const auto header = edit.header;
                const std::string key = edit.pathKey;
                ask(header, key, "Seabass added this track to " + path + "; rekordbox doesn't have it there.",
                    "Take it out of " + path + " in " + engineName, "Keep it in " + path, {std::move(edit)}, {});
            }
        }
        out.membership = std::move(stay);
        for (const std::uint32_t id : unknownOrder) {
            auto &group = unknown[id];
            const std::string path = quoted(std::as_const(group.front().playlistPath));
            const auto header = group.front().header;
            const std::string key = group.size() == 1 ? group.front().pathKey : std::string();
            std::vector<std::string> held;
            std::vector<EngineUpdateEdit> choice;
            std::string titles;
            constexpr std::size_t Named = 3;
            for (std::size_t i = 0; i < group.size(); ++i) {
                if (i > 0) {
                    held.push_back(group[i].header.key);
                }
                if (i < Named) {
                    const Track &track = group[i].track;
                    titles += (i ? ", " : "") + quoted(track.title.empty() ? track.filename : track.title);
                }
            }
            for (auto &edit : group) {
                choice.emplace_back(std::move(edit));
            }
            const std::size_t n = choice.size();
            if (n == 1) {
                ask(header, key,
                    "rekordbox no longer has this track in " + path
                        + ". Seabass can't tell whether it was taken out in rekordbox or put there in Seabass.",
                    "Take it out of " + path + " in " + engineName, "Keep it in " + path, std::move(choice), {});
                continue;
            }
            ask(header, key,
                "rekordbox no longer has these " + std::to_string(n) + " tracks in " + path + ": " + titles
                    + (n > Named ? " and " + std::to_string(n - Named) + " more" : std::string())
                    + ". Seabass can't tell whether they were taken out in rekordbox or put there in Seabass.",
                "Take these " + std::to_string(n) + " tracks out of " + path + " in " + engineName,
                "Keep them in " + path, std::move(choice), std::move(held));
        }
    }

    void planMetadata()
    {
        const std::string engineName = catalogDisplayName("engine");
        for (const auto &[key, r] : rByKey) {
            const Track *e = engineRow(key);
            if (!e || duplicateKeys.count(key)) {
                continue;
            }
            const BaselineTrack *b = base ? base->findTrack(key) : nullptr;
            const auto edit = [&](MetadataEdit::Field field, MetadataEdit::Direction direction) {
                MetadataEdit m;
                m.field = field;
                m.direction = direction;
                m.rekordbox = *r;
                m.engine = *e;
                m.pathKey = key;
                return m;
            };

            // Rating.
            const auto rv = effectiveRating(r->rating);
            const auto ev = effectiveRating(e->rating);
            if (rv != ev) {
                const std::string itemKeyText = ratingItemKey(key);
                const std::string state = "rating:" + (rv ? std::to_string(*rv) : std::string("none"));
                const auto toEngine = [&](std::optional<int> value, bool checked, EngineUpdateReason reason,
                                          std::string text) {
                    auto m = edit(MetadataEdit::Field::Rating, MetadataEdit::Direction::ToEngine);
                    m.rating = value;
                    m.header = makeHeader(itemKeyText, checked, false, reason, std::move(text), state);
                    return m;
                };
                const auto toRekordbox = [&](std::optional<int> value, bool checked, EngineUpdateReason reason,
                                             std::string text) {
                    auto m = edit(MetadataEdit::Field::Rating, MetadataEdit::Direction::ToRekordbox);
                    m.rating = value;
                    m.header = makeHeader(itemKeyText, checked, false, reason, std::move(text), state);
                    return m;
                };
                const auto conflictOf = [&](EngineUpdateReason reason, std::string text) {
                    EngineUpdateConflict c;
                    c.header = makeHeader(itemKeyText, false, true, reason, std::move(text), state);
                    c.pathKey = key;
                    c.rekordboxSide = rv ? "Set the rating in " + engineName + " to " + starsText(rv) + " (rekordbox's)"
                                         : "Clear the rating in " + engineName + " (rekordbox has none)";
                    c.engineSide = ev ? "Keep " + engineName + "'s " + starsText(ev)
                                      : "Leave " + engineName + " without a rating";
                    return c;
                };
                if (b) {
                    const auto bv = effectiveRating(b->rating);
                    if (bv == ev && !rv) {
                        if (b->ratingOrigin == ValueOrigin::Seabass) {
                            auto restore = toRekordbox(bv, true, EngineUpdateReason::ExportDropped,
                                                       "rekordbox's export dropped the rating Seabass had written ("
                                                           + starsText(bv) + "); it goes back");
                            restore.restoresSeabassWrite = true;
                            out.restoresToRekordbox.push_back(std::move(restore));
                        } else if (b->ratingOrigin == ValueOrigin::Rekordbox) {
                            out.metadataToEngine.push_back(
                                toEngine(rv, true, EngineUpdateReason::RekordboxChanged,
                                         "rekordbox cleared the rating (" + starsText(bv) + ")" + since()));
                        } else {
                            auto c = conflictOf(EngineUpdateReason::OriginUnknown,
                                                "rekordbox no longer has the rating " + engineName + " has ("
                                                    + starsText(ev)
                                                    + "), and nothing recorded whether Seabass or rekordbox wrote it");
                            c.rekordboxChoice.emplace_back(toEngine(rv, true, EngineUpdateReason::OriginUnknown,
                                                                    c.rekordboxSide));
                            c.engineSide = "Keep " + engineName + "'s " + starsText(ev)
                                + " and write the rating back onto rekordbox";
                            c.engineChoice.emplace_back(toRekordbox(ev, true, EngineUpdateReason::OriginUnknown,
                                                                    "Put " + starsText(ev) + " back on rekordbox"));
                            out.conflicts.push_back(std::move(c));
                        }
                    } else if (bv == ev && b->ratingOrigin == ValueOrigin::Seabass) {
                        // As a cue Seabass wrote (#560): the export may have
                        // brought back rekordbox's old rating.
                        auto c = conflictOf(EngineUpdateReason::OriginUnknown,
                                            "rekordbox has " + starsText(rv) + " where Seabass wrote " + starsText(bv)
                                                + ", which " + engineName
                                                + " still has: nothing recorded whether rekordbox changed it or an "
                                                  "export brought back an older one");
                        c.rekordboxChoice.emplace_back(
                            toEngine(rv, true, EngineUpdateReason::OriginUnknown, c.rekordboxSide));
                        out.conflicts.push_back(std::move(c));
                    } else if (bv == ev) {
                        out.metadataToEngine.push_back(toEngine(rv, true, EngineUpdateReason::RekordboxChanged,
                                                                "rekordbox changed the rating from " + starsText(bv)
                                                                    + " to " + starsText(rv) + since()));
                    } else if (bv == rv) {
                        EngineOwnItem kept;
                        kept.engine = *e;
                        kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                                 engineName + " changed the rating from " + starsText(bv) + " to "
                                                     + starsText(ev) + " after Seabass last recorded the stick",
                                                 state);
                        out.engineOwnKept.push_back(std::move(kept));
                    } else {
                        auto c = conflictOf(EngineUpdateReason::BothChanged,
                                            "Both sides changed the rating since Seabass last recorded the stick "
                                            "(rekordbox "
                                                + starsText(rv) + ", " + engineName + " " + starsText(ev)
                                                + ", recorded " + starsText(bv) + ")");
                        c.rekordboxChoice.emplace_back(
                            toEngine(rv, true, EngineUpdateReason::BothChanged, c.rekordboxSide));
                        out.conflicts.push_back(std::move(c));
                    }
                } else if (rv && ev) {
                    // No record: only two ratings that are both set and
                    // differ are a question.
                    auto c = conflictOf(EngineUpdateReason::NoBaselineValuesDiffer,
                                        "Ratings differ (rekordbox " + starsText(rv) + ", " + engineName + " "
                                            + starsText(ev) + ") and no earlier record says which side changed");
                    c.rekordboxChoice.emplace_back(
                        toEngine(rv, true, EngineUpdateReason::NoBaselineValuesDiffer, c.rekordboxSide));
                    out.conflicts.push_back(std::move(c));
                } else if (ev) {
                    // Clearing Engine's rating would be destructive and
                    // unattributed: it is Engine's own until a record says
                    // otherwise.
                    EngineOwnItem kept;
                    kept.engine = *e;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::NoBaselineEngineValue,
                                             engineName + "'s own rating (" + starsText(ev)
                                                 + "): rekordbox has none, and with no earlier record nothing is "
                                                   "removed",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                } else {
                    out.metadataToEngine.push_back(toEngine(rv, true, EngineUpdateReason::NoBaselineAddition,
                                                            "No earlier record of this stick: rekordbox has a rating ("
                                                                + starsText(rv) + ") and " + engineName
                                                                + " has none"));
                }
            }

            // Comment. No origin is recorded for comments, so a comment
            // rekordbox lacks is never assumed dropped or deleted.
            if (r->comment != e->comment) {
                const std::string itemKeyText = commentItemKey(key);
                const std::string state = "comment:" + r->comment;
                const auto toEngine = [&](bool checked, EngineUpdateReason reason, std::string text) {
                    auto m = edit(MetadataEdit::Field::Comment, MetadataEdit::Direction::ToEngine);
                    m.comment = r->comment;
                    m.header = makeHeader(itemKeyText, checked, false, reason, std::move(text), state);
                    return m;
                };
                const auto conflictOf = [&](EngineUpdateReason reason, std::string text) {
                    EngineUpdateConflict c;
                    c.header = makeHeader(itemKeyText, false, true, reason, std::move(text), state);
                    c.pathKey = key;
                    c.rekordboxSide = r->comment.empty()
                        ? "Clear the comment in " + engineName + " (rekordbox has none)"
                        : "Set the comment in " + engineName + " to " + shortQuoted(r->comment) + " (rekordbox's)";
                    c.engineSide = e->comment.empty() ? "Leave " + engineName + " without a comment"
                                                      : "Keep " + engineName + "'s comment " + shortQuoted(e->comment);
                    c.rekordboxChoice.emplace_back(toEngine(true, reason, c.rekordboxSide));
                    return c;
                };
                if (b && b->comment == e->comment && !r->comment.empty()) {
                    out.metadataToEngine.push_back(
                        toEngine(true, EngineUpdateReason::RekordboxChanged, "rekordbox changed the comment" + since()));
                } else if (b && b->comment == e->comment) {
                    out.conflicts.push_back(conflictOf(EngineUpdateReason::OriginUnknown,
                                                       "rekordbox no longer has the comment " + engineName
                                                           + " has, and nothing recorded who wrote it"));
                } else if (b && b->comment == r->comment) {
                    EngineOwnItem kept;
                    kept.engine = *e;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                             engineName + " changed the comment after Seabass last recorded the stick",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                } else if (b) {
                    out.conflicts.push_back(conflictOf(EngineUpdateReason::BothChanged,
                                                       "Both sides changed the comment since Seabass last recorded "
                                                       "the stick"));
                } else if (!r->comment.empty() && !e->comment.empty()) {
                    out.conflicts.push_back(conflictOf(EngineUpdateReason::NoBaselineValuesDiffer,
                                                       "Comments differ and no earlier record says which side "
                                                       "changed"));
                } else if (!e->comment.empty()) {
                    EngineOwnItem kept;
                    kept.engine = *e;
                    kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::NoBaselineEngineValue,
                                             engineName
                                                 + "'s own comment: rekordbox has none, and with no earlier record "
                                                   "nothing is removed",
                                             state);
                    out.engineOwnKept.push_back(std::move(kept));
                } else {
                    out.metadataToEngine.push_back(toEngine(true, EngineUpdateReason::NoBaselineAddition,
                                                            "No earlier record of this stick: rekordbox has a comment "
                                                            "and "
                                                                + engineName + " has none"));
                }
            }
        }
    }

    bool declinedAt(const CueItemState &item) const
    {
        if (!base) {
            return false;
        }
        const auto it = base->declined.find(item.key);
        return it != base->declined.end() && it->second == item.rekordboxState;
    }

    // A cue row's header: the first item names it, every item is listed.
    static EngineUpdateItemHeader cueHeader(const std::vector<CueItemState> &items, bool checked, bool conflict,
                                            EngineUpdateReason reason, std::string text,
                                            std::vector<std::string> dependsOn = {})
    {
        EngineUpdateItemHeader header =
            makeHeader(items.front().key, checked, conflict, reason, std::move(text), "", std::move(dependsOn));
        header.rekordboxState = items.front().rekordboxState;
        header.cueItems = items;
        return header;
    }

    static SyncPlan cuePlan(const Track &r, const Track &e, SyncPlan::Direction direction, std::vector<CuePoint> cues,
                            double toleranceMs)
    {
        SyncPlan plan;
        plan.match = SyncMatch{r, e};
        const bool targetEmpty = direction == SyncPlan::Direction::ToB ? e.cues.empty() : r.cues.empty();
        const SyncPlan::Kind onlySource =
            direction == SyncPlan::Direction::ToB ? SyncPlan::Kind::AOnly : SyncPlan::Kind::BOnly;
        plan.kind = targetEmpty ? onlySource : SyncPlan::Kind::Conflict;
        plan.direction = direction;
        plan.cuesToApply = std::move(cues);
        plan.positionToleranceMs = toleranceMs;
        return plan;
    }

    // Cues of every pair whose two rows exist. A new track's cues ride in
    // its TrackToAdd; a file Engine lists twice is its own conflict.
    void planCues()
    {
        for (const auto &[key, r] : rByKey) {
            const Track *e = engineRow(key);
            if (!e || duplicateKeys.count(key) || addedKeys.count(key)) {
                continue;
            }
            const BaselineTrack *b = base ? base->findTrack(key) : nullptr;
            if (b) {
                planTrackCues(key, *r, *e, *b);
            } else {
                planTrackCuesWithoutBaseline(key, *r, *e);
            }
        }
    }

    // Every cue item of a pair, for a row of the fallback: rekordbox's
    // pads and memory cues, and the pads and cue point only Engine has.
    std::vector<CueItemState> fallbackItems(const std::string &key, const Track &r, const Track &e,
                                            double toleranceMs) const
    {
        const std::vector<CuePoint> rC = withoutJunkCues(r.cues);
        std::vector<CuePoint> eHot;
        std::vector<CuePoint> eMain;
        for (const CuePoint &cue : withoutJunkCues(e.cues)) {
            (isHotCue(cue) ? eHot : eMain).push_back(cue);
        }
        std::map<int, std::vector<CuePoint>> pads;
        std::vector<CuePoint> memory;
        for (const CuePoint &cue : rC) {
            if (isHotCue(cue)) {
                pads[cue.hotCueNumber].push_back(cue);
            } else {
                memory.push_back(cue);
            }
        }
        for (const CuePoint &cue : cuesFromEngine(eHot, rC, toleranceMs).hotCues) {
            pads[cue.hotCueNumber];
        }
        std::vector<CueItemState> items;
        std::set<std::string> seen;
        const auto add = [&](const std::string &itemKeyText, const std::string &state) {
            if (seen.insert(itemKeyText).second) {
                items.push_back(CueItemState{itemKeyText, engineUpdateStateHash(state)});
            }
        };
        for (const auto &[pad, cues] : pads) {
            add(cueItemKey(key, padCue(pad)), padState(pad, cues));
        }
        for (const CuePoint &cue : byPosition(memory)) {
            add(cueItemKey(key, cue), memoryState(&cue));
        }
        for (const CuePoint &cue : eMain) {
            const bool rekordboxHas = std::any_of(memory.begin(), memory.end(), [&](const CuePoint &own) {
                return sameCuePlace(own, cue, toleranceMs);
            });
            if (!rekordboxHas) {
                add(cueItemKey(key, cue), memoryState(nullptr));
            }
        }
        return items;
    }

    // No record of the track: exactly what Sync Cue Points decides for the
    // pair (SyncPlanner::plan), so the first run is that page's behaviour.
    void planTrackCuesWithoutBaseline(const std::string &key, const Track &r, const Track &e)
    {
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, {}, {});
        if (!plan.needsChoice && plan.direction == SyncPlan::Direction::None) {
            return;
        }
        const std::vector<CueItemState> items = fallbackItems(key, r, e, plan.positionToleranceMs);
        if (items.empty()) {
            return;  // nothing to name it by; cannot happen with cues on either side
        }
        const std::string engineName = catalogDisplayName("engine");
        if (plan.needsChoice) {
            EngineUpdateConflict conflict;
            conflict.header = cueHeader(items, false, true, EngineUpdateReason::NoBaselineCues, plan.reasonText);
            conflict.pathKey = key;
            conflict.rekordboxSide = "Use rekordbox's cues in " + engineName;
            conflict.engineSide = "Copy " + engineName + "'s cues to rekordbox";
            SyncPlan toEngine = plan;
            toEngine.needsChoice = false;
            toEngine.direction = SyncPlan::Direction::ToB;
            toEngine.cuesToApply = plan.cuesIfAWins;
            conflict.rekordboxChoice.emplace_back(
                CueEdit{cueHeader(items, true, false, EngineUpdateReason::NoBaselineCues, conflict.rekordboxSide),
                        toEngine, key});
            SyncPlan toRekordbox = plan;
            toRekordbox.needsChoice = false;
            toRekordbox.direction = SyncPlan::Direction::ToA;
            toRekordbox.cuesToApply = plan.cuesIfBWins;
            conflict.engineChoice.emplace_back(CueEdit{
                cueHeader(items, true, false, EngineUpdateReason::NoBaselineCues, conflict.engineSide),
                toRekordbox, key});
            out.conflicts.push_back(std::move(conflict));
            return;
        }
        const bool ontoEngine = plan.direction == SyncPlan::Direction::ToB;
        // Engine's cues over rekordbox's 0:00 ones or its empty pads: said
        // as the baseline's rule says it, the record or its absence changes
        // nothing.
        if (plan.reason == SyncPlan::Reason::StartCueOverEngine || plan.reason == SyncPlan::Reason::EngineOverEmptyPad) {
            out.cuesToRekordbox.push_back(CueEdit{
                cueHeader(items, true, false,
                          plan.reason == SyncPlan::Reason::StartCueOverEngine ? EngineUpdateReason::StartCueOverEngine
                                                                              : EngineUpdateReason::EngineOverEmptyPad,
                          plan.reasonText),
                plan, key});
            return;
        }
        CueEdit edit{cueHeader(items, true, false, EngineUpdateReason::NoBaselineCues,
                               ontoEngine ? "No earlier record of this stick: rekordbox's cues go to " + engineName
                                       + ", as Sync Cue Points decides"
                                          : "No earlier record of this stick: " + engineName
                                       + "'s cues go to rekordbox, as Sync Cue Points decides"),
                     plan, key};
        (ontoEngine ? out.cuesToEngine : out.cuesToRekordbox).push_back(std::move(edit));
    }

    // The three-way merge of one track's cues. Each pad is an item, each
    // memory cue or loop another, named by the baseline's place. Engine is
    // read in rekordbox's terms (cuesFromEngine against rekordbox's cues
    // and the baseline's memory cues): a pad at a memory cue's place is
    // that memory cue. What rekordbox changed is applied onto Engine's
    // set, which is translated back (translateCuesForEngine against
    // Engine's cues, so nothing shuffles pads) and written only when it
    // differs from what Engine has.
    void planTrackCues(const std::string &key, const Track &r, const Track &e, const BaselineTrack &b)
    {
        const std::string engineName = catalogDisplayName("engine");
        const CueTolerance tolerance = cueToleranceFor(r.bpm, e.bpm);
        const double tol = tolerance.ms;
        const std::vector<CuePoint> rC = withoutJunkCues(r.cues);
        std::vector<CuePoint> eC = withoutJunkCues(e.cues);
        // Engine's cues in the first second stay, and their pads are taken.
        // Where rekordbox has a real cue for such a pad and Engine none,
        // the early one counts after all, in the record too: the three-way
        // rule decides the pad, or the DJ (as SyncPlanner::plan).
        std::vector<int> startPads;
        std::set<int> startPadsCompared;
        const auto holdsCueOn = [](const std::vector<CuePoint> &cues, int pad) {
            return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
                return isHotCue(cue) && cue.hotCueNumber == pad && !cue.isLoop;
            });
        };
        for (const CuePoint &cue : startCuesOf(e.cues)) {
            if (!isHotCue(cue)) {
                continue;
            }
            startPads.push_back(cue.hotCueNumber);
            if (holdsCueOn(rC, cue.hotCueNumber) && !holdsCueOn(eC, cue.hotCueNumber)) {
                eC.push_back(cue);
                startPadsCompared.insert(cue.hotCueNumber);
            }
        }

        std::map<int, std::vector<CuePoint>> rHot;
        std::map<int, std::vector<const BaselineCue *>> bHot;
        std::vector<CuePoint> rMem;
        std::vector<const BaselineCue *> bMem;
        for (const CuePoint &cue : rC) {
            if (isHotCue(cue)) {
                rHot[cue.hotCueNumber].push_back(cue);
            } else {
                rMem.push_back(cue);
            }
        }
        for (const BaselineCue &cue : b.cues) {
            if (isJunkCue(cue.cue)
                && !(isHotCue(cue.cue) && cue.cue.positionMs >= 0.0 && startPadsCompared.count(cue.cue.hotCueNumber))) {
                continue;
            }
            if (isHotCue(cue.cue)) {
                bHot[cue.cue.hotCueNumber].push_back(&cue);
            } else {
                bMem.push_back(&cue);
            }
        }
        rMem = byPosition(rMem);
        std::stable_sort(bMem.begin(), bMem.end(), [](const BaselineCue *x, const BaselineCue *y) {
            return x->cue.positionMs < y->cue.positionMs;
        });

        // Engine in rekordbox's terms. The cue point (Engine's one memory
        // cue) is kept apart: it holds a memory cue rekordbox has, but no
        // write removes it and none is planned for it.
        std::vector<CuePoint> reference = rC;
        for (const BaselineCue *cue : bMem) {
            const bool inR = std::any_of(rMem.begin(), rMem.end(),
                                         [&](const CuePoint &own) { return sameCuePlace(own, cue->cue, tol); });
            if (!inR) {
                reference.push_back(cue->cue);
            }
        }
        std::vector<CuePoint> eHotCues;
        std::vector<CuePoint> eMain;
        for (const CuePoint &cue : eC) {
            (isHotCue(cue) ? eHotCues : eMain).push_back(cue);
        }
        const CuesFromEngine seen = cuesFromEngine(eHotCues, reference, tol, startPads);
        std::map<int, std::vector<CuePoint>> eHot;
        for (const CuePoint &cue : seen.hotCues) {
            eHot[cue.hotCueNumber].push_back(cue);
        }
        const std::vector<CuePoint> leftOut = translateCuesForEngine(rC, eC, tol, e.cueTimelineShiftMs, startPads).leftOut;
        // rekordbox's cues at 0:00 on pads where Engine holds a real cue:
        // export noise over Engine's, never a change of rekordbox's
        // (startCuesOverEngine). Engine's cue goes back onto rekordbox.
        const std::vector<StartCueOverEngine> startCues = startCuesOverEngine(r.cues, seen.hotCues);
        const auto startCueOn = [&](int pad) -> const StartCueOverEngine * {
            for (const StartCueOverEngine &over : startCues) {
                if (over.pad == pad) {
                    return &over;
                }
            }
            return nullptr;
        };
        // Pads where rekordbox holds nothing of a kind Engine holds there
        // (engineCuesOverEmptyPads): an empty rekordbox pad never beats an
        // Engine cue, so Engine's goes back onto rekordbox.
        const std::vector<EngineCuesOverEmptyPad> emptyPads = engineCuesOverEmptyPads(r.cues, seen.hotCues, tol);
        const auto emptyPadOn = [&](int pad) -> const EngineCuesOverEmptyPad * {
            for (const EngineCuesOverEmptyPad &over : emptyPads) {
                if (over.pad == pad) {
                    return &over;
                }
            }
            return nullptr;
        };

        // The target in rekordbox's terms, Engine's set to begin with.
        std::map<int, std::vector<CuePoint>> tHot = eHot;
        std::vector<CuePoint> tMem = seen.memoryCues;

        const auto samePad = [&](const std::vector<CuePoint> &x, const std::vector<CuePoint> &y) {
            return sameCuesForSync(x, y, tol);
        };
        const auto within = [&](const std::vector<CuePoint> &list, const CuePoint &cue) {
            return std::count_if(list.begin(), list.end(),
                                 [&](const CuePoint &other) { return sameCuePlace(other, cue, tol); });
        };
        const auto cuesOf = [](const std::vector<const BaselineCue *> &list) {
            std::vector<CuePoint> cues;
            for (const BaselineCue *cue : list) {
                cues.push_back(cue->cue);
            }
            return cues;
        };
        const auto originOf = [](const std::vector<const BaselineCue *> &list) {
            // One origin for the pad: all its cues agree, else nobody knows.
            const ValueOrigin origin = list.empty() ? ValueOrigin::Unknown : list.front()->origin;
            for (const BaselineCue *cue : list) {
                if (cue->origin != origin) {
                    return ValueOrigin::Unknown;
                }
            }
            return origin;
        };
        const auto removeMemory = [tol](std::vector<CuePoint> &list, const CuePoint &cue) {
            std::erase_if(list, [&](const CuePoint &other) { return sameCuePlace(other, cue, tol); });
        };
        const auto keptAsEngineOwn = [&](const std::string &itemKeyText, const std::string &state, std::string text) {
            EngineOwnItem kept;
            kept.engine = e;
            kept.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                                     std::move(text) + " after Seabass last recorded the stick", state);
            out.engineOwnKept.push_back(std::move(kept));
        };

        struct Pending
        {
            CueItemState item;
            EngineUpdateReason reason;
            std::string text;
            // A conflict's two buttons for this one cue: the object, the
            // action and the value ("Set pad 3 in Engine to 1:07.751,
            // rekordbox's position" / "Keep pad 3 in Engine at 0:30.251").
            std::string rekordboxLabel;
            std::string engineLabel;
        };
        using Target = std::pair<std::map<int, std::vector<CuePoint>> *, std::vector<CuePoint> *>;
        std::vector<Pending> toEngine;
        std::vector<Pending> restored;
        std::vector<Pending> conflicting;
        std::vector<std::function<void(Target)>> rekordboxWay;  // each conflict item resolved rekordbox's way
        std::vector<CuePoint> restoreCues;  // checked restores
        std::vector<Pending> overStart;             // pads whose 0:00 cue Engine's replaces
        std::vector<StartCueOverEngine> goingBack;  // their cues, for every write onto rekordbox
        std::vector<Pending> overEmpty;                // pads rekordbox holds nothing of Engine's kind on
        std::vector<EngineCuesOverEmptyPad> emptyGoingBack;  // their cues, for every write onto rekordbox
        std::vector<CuePoint> unknownCues;  // Engine's way of the conflicts nobody recorded the origin of

        // Pads.
        std::set<int> pads;
        for (const auto *map : {&rHot, &eHot}) {
            for (const auto &[pad, _] : *map) {
                pads.insert(pad);
            }
        }
        for (const auto &[pad, _] : bHot) {
            pads.insert(pad);
        }
        for (const int pad : pads) {
            if (pad < 1 || pad > EngineHotCuePads) {
                continue;  // Engine has eight pads; nothing beyond them is compared or written
            }
            const std::vector<CuePoint> rn = rHot.count(pad) ? rHot.at(pad) : std::vector<CuePoint>{};
            const std::vector<CuePoint> en = eHot.count(pad) ? eHot.at(pad) : std::vector<CuePoint>{};
            const std::vector<const BaselineCue *> bnRows =
                bHot.count(pad) ? bHot.at(pad) : std::vector<const BaselineCue *>{};
            const std::vector<CuePoint> bn = cuesOf(bnRows);
            if (samePad(rn, en)) {
                continue;
            }
            const std::string itemKeyText = cueItemKey(key, padCue(pad));
            const std::string state = padState(pad, rn);
            const CueItemState item{itemKeyText, engineUpdateStateHash(state)};
            const std::string padName = "pad " + std::to_string(pad);
            // Before the three-way rule: whatever the baseline says, a 0:00
            // cue over Engine's is not rekordbox removing or moving it, nor
            // a conflict, nor Engine's own to leave alone.
            if (const StartCueOverEngine *over = startCueOn(pad)) {
                if (declinedAt(item)) {
                    cueSuppressed.insert(item.key);
                    continue;
                }
                overStart.push_back(Pending{item, EngineUpdateReason::StartCueOverEngine, {}});
                goingBack.push_back(*over);
                continue;
            }
            // Before the three-way rule too: rekordbox holds nothing of a
            // kind Engine holds on the pad, and Engine's goes back, whatever
            // the baseline says (Sebastian, 2026-10-10: "if rb has no cue
            // and engine 1, and rb was synched, engine wins!"). Recorded
            // empty or as Engine has it, of Seabass's, of unknown origin:
            // the same. Two exceptions, both decided below as before: a cue
            // the baseline records as rekordbox's own that rekordbox no
            // longer has was deleted in rekordbox and comes off Engine
            // (RekordboxRemoved); and a pad Seabass wrote that the export
            // dropped whole is the restore, ExportDropped, the same write in
            // its own words.
            if (const EngineCuesOverEmptyPad *over = emptyPadOn(pad)) {
                const bool rekordboxDeleted = std::any_of(bnRows.begin(), bnRows.end(), [&](const BaselineCue *row) {
                    return row->origin == ValueOrigin::Rekordbox && within(rn, row->cue) == 0;
                });
                const bool restore = rn.empty() && samePad(bn, en) && originOf(bnRows) == ValueOrigin::Seabass;
                if (!rekordboxDeleted && !restore) {
                    if (declinedAt(item)) {
                        cueSuppressed.insert(item.key);
                        continue;
                    }
                    overEmpty.push_back(Pending{item, EngineUpdateReason::EngineOverEmptyPad, {}});
                    emptyGoingBack.push_back(*over);
                    continue;
                }
            }
            if (samePad(bn, rn)) {
                keptAsEngineOwn(itemKeyText, state,
                                bn.empty()   ? engineName + " set " + padName + " (" + places(en) + ")"
                                : en.empty() ? engineName + " cleared " + padName + " (" + places(bn) + ")"
                                             : engineName + " set " + padName + " to " + places(en) + " (was "
                                        + places(bn) + ")");
                continue;
            }
            if (declinedAt(item)) {
                cueSuppressed.insert(item.key);
                continue;
            }
            if (samePad(bn, en)) {
                const bool seabassWrote = std::any_of(bnRows.begin(), bnRows.end(), [](const BaselineCue *row) {
                    return row->origin == ValueOrigin::Seabass;
                });
                if (!rn.empty() && seabassWrote) {
                    // rekordbox's own collection never saw Seabass's cue, so
                    // this is as likely the export bringing back the old one
                    // as a change in rekordbox (#560): asked, never ticked.
                    conflicting.push_back(Pending{item, EngineUpdateReason::OriginUnknown,
                                                  "rekordbox has " + padName + " at " + places(rn)
                                                      + " where Seabass wrote " + places(bn) + ", which " + engineName
                                                      + " still has: nothing recorded whether rekordbox changed it "
                                                        "or an export brought back an older one",
                                                  "Set " + padName + " in " + engineName + " to " + places(rn)
                                                      + ", rekordbox's position",
                                                  "Keep " + padName + " in " + engineName + " at " + places(en)});
                    rekordboxWay.push_back([pad, rn](Target t) { (*t.first)[pad] = rn; });
                    continue;
                }
                if (!rn.empty()) {
                    tHot[pad] = rn;
                    toEngine.push_back(bn.empty() ? Pending{item, EngineUpdateReason::RekordboxAdded,
                                                            "rekordbox set " + padName + " (" + places(rn) + ")"}
                                                  : Pending{item, EngineUpdateReason::RekordboxChanged,
                                                            "rekordbox set " + padName + " to " + places(rn)
                                                                + " (was " + places(bn) + ")"});
                    continue;
                }
                switch (originOf(bnRows)) {
                case ValueOrigin::Seabass:
                    restoreCues.insert(restoreCues.end(), bn.begin(), bn.end());
                    restored.push_back(Pending{item, EngineUpdateReason::ExportDropped, {}});
                    break;
                case ValueOrigin::Rekordbox:
                    tHot.erase(pad);
                    toEngine.push_back(Pending{item, EngineUpdateReason::RekordboxRemoved,
                                               "rekordbox cleared " + padName + " (" + places(bn) + ")"});
                    break;
                case ValueOrigin::Unknown:
                    conflicting.push_back(Pending{item, EngineUpdateReason::OriginUnknown,
                                                  "rekordbox no longer has " + padName + " (" + places(bn)
                                                      + "), which " + engineName
                                                      + " has, and nothing recorded whether Seabass or rekordbox "
                                                        "put it there",
                                                  "Remove " + padName + " from " + engineName
                                                      + " (rekordbox has no cue there)",
                                                  "Keep " + padName + " in " + engineName
                                                      + " and write it back onto rekordbox"});
                    rekordboxWay.push_back([pad](Target t) { t.first->erase(pad); });
                    unknownCues.insert(unknownCues.end(), bn.begin(), bn.end());
                    break;
                }
                continue;
            }
            // All three differ.
            conflicting.push_back(Pending{item, EngineUpdateReason::BothChanged,
                                          describePadDifference(rn, en, "rekordbox", engineName, tolerance)
                                              + "; both sides changed it since Seabass last recorded the stick "
                                                "(recorded "
                                              + places(bn) + ")",
                                          rn.empty() ? "Clear " + padName + " in " + engineName
                                                  + " (rekordbox has no cue there)"
                                                     : "Set " + padName + " in " + engineName + " to " + places(rn)
                                                  + ", rekordbox's position",
                                          en.empty() ? "Leave " + padName + " in " + engineName + " empty"
                                                     : "Keep " + padName + " in " + engineName + " at " + places(en)});
            rekordboxWay.push_back([pad, rn](Target t) {
                if (rn.empty()) {
                    t.first->erase(pad);
                } else {
                    (*t.first)[pad] = rn;
                }
            });
        }

        // Memory cues and loops: present or not, by place.
        std::vector<bool> rUsed(rMem.size(), false);
        for (const BaselineCue *row : bMem) {
            const CuePoint &bc = row->cue;
            std::size_t ri = rMem.size();
            for (std::size_t i = 0; i < rMem.size(); ++i) {
                if (!rUsed[i] && sameCuePlace(rMem[i], bc, tol)) {
                    ri = i;
                    break;
                }
            }
            const std::string itemKeyText = cueItemKey(key, bc);
            if (ri < rMem.size()) {
                rUsed[ri] = true;
                const CuePoint &rc = rMem[ri];
                if (within(seen.memoryCues, rc) > 0 || within(eMain, rc) > 0 || within(leftOut, rc) > 0) {
                    continue;
                }
                keptAsEngineOwn(itemKeyText, memoryState(&rc), engineName + " took out " + memoryName(bc));
                continue;
            }
            // rekordbox lacks it. Engine's cue point alone is not a pad to
            // take out, so only a pad counts as Engine having it for a
            // removal or a question. That held for a restore of Seabass's
            // own write too, until 2026-10-17: Sync Cue Points used to copy
            // Engine's cue point onto rekordbox as a memory cue, and a
            // re-export dropping it was put back here. The cue point is
            // Engine's own now (sync_planning.cpp, planWithEngine), so a
            // memory cue that was only ever its copy stays gone.
            const auto translations = within(seen.memoryCues, bc);
            if (translations == 0) {
                continue;
            }
            const CueItemState item{itemKeyText, engineUpdateStateHash(memoryState(nullptr))};
            if (declinedAt(item)) {
                cueSuppressed.insert(item.key);
                continue;
            }
            // Every pad Engine has there sits on a pad Engine DJ's import
            // would not have given the cue: a hot cue of Engine's own as
            // likely as the translation.
            const auto uncertainHere = std::count_if(seen.uncertain.begin(), seen.uncertain.end(),
                                                     [&](const CuesFromEngine::Uncertain &u) {
                                                         return sameCuePlace(u.memory, bc, tol);
                                                     });
            const bool uncertainOnly = uncertainHere >= translations;
            if (row->origin == ValueOrigin::Seabass) {
                restoreCues.push_back(bc);
                restored.push_back(Pending{item, EngineUpdateReason::ExportDropped, {}});
            } else if (uncertainOnly) {
                int pad = 0;
                for (const auto &u : seen.uncertain) {
                    if (sameCuePlace(u.memory, bc, tol)) {
                        pad = u.pad.hotCueNumber;
                        break;
                    }
                }
                conflicting.push_back(Pending{item, EngineUpdateReason::EngineMemoryOrHotCue,
                                              engineName + " pad " + std::to_string(pad) + " sits where rekordbox had "
                                                  + memoryName(bc)
                                                  + ", which it no longer has: that cue on " + engineName
                                                  + ", or a hot cue of " + engineName + "'s own?",
                                              "Remove pad " + std::to_string(pad) + " from " + engineName
                                                  + " (rekordbox no longer has " + memoryName(bc) + ")",
                                              "Keep pad " + std::to_string(pad) + " in " + engineName
                                                  + " as a hot cue of its own"});
                rekordboxWay.push_back([removeMemory, bc](Target t) { removeMemory(*t.second, bc); });
            } else if (row->origin == ValueOrigin::Rekordbox) {
                removeMemory(tMem, bc);
                toEngine.push_back(
                    Pending{item, EngineUpdateReason::RekordboxRemoved, "rekordbox removed " + memoryName(bc)});
            } else {
                conflicting.push_back(Pending{item, EngineUpdateReason::OriginUnknown,
                                              "rekordbox no longer has " + memoryName(bc) + ", which " + engineName
                                                  + " has, and nothing recorded whether Seabass or rekordbox put "
                                                    "it there",
                                              "Remove " + memoryName(bc) + " from " + engineName
                                                  + " (rekordbox has no cue there)",
                                              "Keep " + memoryName(bc) + " in " + engineName
                                                  + " and write it back onto rekordbox"});
                rekordboxWay.push_back([removeMemory, bc](Target t) { removeMemory(*t.second, bc); });
                unknownCues.push_back(bc);
            }
        }
        for (std::size_t i = 0; i < rMem.size(); ++i) {
            const CuePoint &rc = rMem[i];
            if (rUsed[i] || within(seen.memoryCues, rc) > 0 || within(eMain, rc) > 0 || within(leftOut, rc) > 0) {
                continue;  // level, or no pad is free for it on Engine
            }
            const CueItemState item{cueItemKey(key, rc), engineUpdateStateHash(memoryState(&rc))};
            if (declinedAt(item)) {
                cueSuppressed.insert(item.key);
                continue;
            }
            tMem.push_back(rc);
            toEngine.push_back(Pending{item, EngineUpdateReason::RekordboxAdded, "rekordbox added " + memoryName(rc)});
        }

        // Rows.
        const auto itemsOf = [](const std::vector<Pending> &list) {
            std::vector<CueItemState> items;
            for (const auto &p : list) {
                items.push_back(p.item);
            }
            return items;
        };
        // The target written onto Engine, or nothing when Engine already
        // holds it.
        const auto ontoEngine = [&](const std::map<int, std::vector<CuePoint>> &hot,
                                    const std::vector<CuePoint> &memory) -> std::optional<SyncPlan> {
            std::vector<CuePoint> cues;
            for (const auto &[pad, list] : hot) {
                cues.insert(cues.end(), list.begin(), list.end());
            }
            cues.insert(cues.end(), memory.begin(), memory.end());
            const EngineCueTranslation translation = translateCuesForEngine(cues, eC, tol, e.cueTimelineShiftMs, startPads);
            const auto withStartCues = [&](const std::vector<CuePoint> &list) {
                return withStartCuesOf(e.cues, eC, list, true);
            };
            if (sameCuesForSync(withStartCues(translation.cues), withStartCues(eC), tol)) {
                return std::nullopt;
            }
            SyncPlan plan =
                cuePlan(r, e, SyncPlan::Direction::ToB, withStartCues(keepExistingColours(translation.cues, eC, tol)), tol);
            plan.cuesLeftOut = translation.leftOut;
            return plan;
        };
        // rekordbox's cues with Engine's over the 0:00 ones and `extra`
        // added: every write onto rekordbox carries Engine's cues back over
        // the start cues, a conflict's choice too, as it is the last write.
        const auto ontoRekordbox = [&](const std::vector<CuePoint> &extra) {
            std::vector<CuePoint> cues =
                withEngineCuesOverEmptyPads(withEngineCuesOverStartCues(r.cues, goingBack), emptyGoingBack);
            cues.insert(cues.end(), extra.begin(), extra.end());
            return cuePlan(r, e, SyncPlan::Direction::ToA, std::move(cues), tol);
        };

        std::vector<std::string> written;
        if (!toEngine.empty()) {
            if (auto plan = ontoEngine(tHot, tMem)) {
                const EngineUpdateReason firstReason = toEngine.front().reason;
                const bool oneReason = std::all_of(toEngine.begin(), toEngine.end(),
                                                   [&](const Pending &p) { return p.reason == firstReason; });
                std::string text;
                const std::size_t shown = std::min<std::size_t>(toEngine.size(), 3);
                for (std::size_t i = 0; i < shown; ++i) {
                    text += (i == 0 ? "" : "; ") + toEngine[i].text;
                }
                if (toEngine.size() > shown) {
                    text += "; and " + std::to_string(toEngine.size() - shown) + " more";
                }
                CueEdit edit{cueHeader(itemsOf(toEngine), true, false,
                                       oneReason ? toEngine.front().reason : EngineUpdateReason::RekordboxChanged,
                                       text + since()),
                             std::move(*plan), key};
                written.push_back(edit.header.key);
                out.cuesToEngine.push_back(std::move(edit));
            }
        }
        // One row onto rekordbox: the restores, Engine's cues over the 0:00
        // ones and over rekordbox's empty pads are one write of the track's
        // whole cue set.
        if (!restored.empty() || !overStart.empty() || !overEmpty.empty()) {
            std::string text;
            if (!restored.empty()) {
                const std::size_t n = restoreCues.size();
                text = "rekordbox's export dropped " + std::to_string(n)
                    + (n == 1 ? " cue Seabass had synced from " + engineName + "; it goes back"
                              : " cues Seabass had synced from " + engineName + "; they go back");
            }
            if (!overStart.empty()) {
                text += (text.empty() ? "" : "; ") + describeStartCuesOverEngine(goingBack);
            }
            if (!overEmpty.empty()) {
                text += (text.empty() ? "" : "; ") + describeEngineCuesOverEmptyPads(emptyGoingBack);
            }
            std::vector<Pending> items = restored;
            items.insert(items.end(), overStart.begin(), overStart.end());
            items.insert(items.end(), overEmpty.begin(), overEmpty.end());
            const EngineUpdateReason reason = !restored.empty() ? EngineUpdateReason::ExportDropped
                : !overStart.empty()                            ? EngineUpdateReason::StartCueOverEngine
                                                                : EngineUpdateReason::EngineOverEmptyPad;
            CueEdit edit{cueHeader(itemsOf(items), true, false, reason, std::move(text)), ontoRekordbox(restoreCues),
                         key};
            if (restored.empty()) {
                // The plan says it as SyncPlanner's would.
                edit.plan.reason = overStart.empty() ? SyncPlan::Reason::EngineOverEmptyPad
                                                     : SyncPlan::Reason::StartCueOverEngine;
                edit.plan.reasonText = edit.header.reasonText;
            }
            written.push_back(edit.header.key);
            out.cuesToRekordbox.push_back(std::move(edit));
        }
        if (!conflicting.empty()) {
            std::string text = conflicting.front().text;
            if (conflicting.size() > 1) {
                const std::size_t more = conflicting.size() - 1;
                text += "; and " + std::to_string(more) + (more == 1 ? " more cue differs" : " more cues differ");
            }
            EngineUpdateConflict conflict;
            conflict.header =
                cueHeader(itemsOf(conflicting), false, true, conflicting.front().reason, std::move(text), written);
            conflict.pathKey = key;
            // One cue: its own words. Several on one track: what each
            // side does to all of them (the reason names the first, the
            // details every one).
            if (conflicting.size() == 1) {
                conflict.rekordboxSide = conflicting.front().rekordboxLabel;
                conflict.engineSide = conflicting.front().engineLabel;
            } else {
                const std::string n = std::to_string(conflicting.size());
                conflict.rekordboxSide = "Set these " + n + " cues in " + engineName + " as rekordbox has them";
                conflict.engineSide = unknownCues.empty()
                    ? "Keep these " + n + " cues in " + engineName + " as they are"
                    : "Keep these " + n + " cues in " + engineName + " and write the ones rekordbox lacks back "
                      "onto rekordbox";
            }
            auto hot = tHot;
            auto memory = tMem;
            for (const auto &resolve : rekordboxWay) {
                resolve(Target{&hot, &memory});
            }
            if (auto plan = ontoEngine(hot, memory)) {
                if (conflicting.front().reason == EngineUpdateReason::EngineMemoryOrHotCue) {
                    plan->reason = SyncPlan::Reason::EngineMemoryOrHotCue;
                }
                conflict.rekordboxChoice.emplace_back(CueEdit{
                    cueHeader(itemsOf(conflicting), true, false, conflicting.front().reason, conflict.rekordboxSide),
                    std::move(*plan), key});
            }
            if (!unknownCues.empty()) {
                std::vector<CuePoint> back = restoreCues;
                back.insert(back.end(), unknownCues.begin(), unknownCues.end());
                conflict.engineChoice.emplace_back(CueEdit{
                    cueHeader(itemsOf(conflicting), true, false, conflicting.front().reason, conflict.engineSide),
                    ontoRekordbox(back), key});
            }
            out.conflicts.push_back(std::move(conflict));
        }
    }

    // Declined items stay out while rekordbox's state of them is the one
    // recorded; a row depending on one that stays out stays out too.
    //
    // A cue row stays out when every cue item it covers is declined at its
    // state; its declined items that rekordbox left alone were already
    // kept out of the rows they would have joined (cueSuppressed).
    void suppressDeclined()
    {
        if (!base || base->declined.empty()) {
            return;
        }
        const auto declined = [&](const std::string &key, const std::string &state) {
            if (declinedForTheOldItem(key)) {
                return false;
            }
            const auto it = base->declined.find(key);
            return it != base->declined.end() && it->second == state;
        };
        std::set<std::string> suppressed;
        eachDecidable(out, [&](auto &rows) {
            for (const auto &row : rows) {
                const auto &items = row.header.cueItems;
                if (items.empty() ? declined(row.header.key, row.header.rekordboxState)
                                  : std::all_of(items.begin(), items.end(), [&](const CueItemState &item) {
                                        return declined(item.key, item.rekordboxState);
                                    })) {
                    suppressed.insert(row.header.key);
                }
            }
        });
        const auto record = [&](std::set<std::string> keys) {
            keys.insert(cueSuppressed.begin(), cueSuppressed.end());
            eachDecidable(out, [&](auto &rows) {
                for (const auto &row : rows) {
                    if (suppressed.count(row.header.key)) {
                        for (const auto &item : row.header.cueItems) {
                            keys.insert(item.key);
                        }
                    }
                }
            });
            out.declinedSuppressed.assign(keys.begin(), keys.end());
        };
        if (suppressed.empty()) {
            record(suppressed);
            return;
        }
        const std::set<std::string> declinedThemselves = suppressed;
        bool grew = true;
        while (grew) {
            grew = false;
            eachDecidable(out, [&](auto &rows) {
                for (const auto &row : rows) {
                    if (suppressed.count(row.header.key)) {
                        continue;
                    }
                    for (const auto &dep : row.header.dependsOn) {
                        if (suppressed.count(dep)) {
                            suppressed.insert(row.header.key);
                            grew = true;
                            break;
                        }
                    }
                }
            });
        }
        // A delete held out only by what it depends on (#137: a move out
        // of the folder, or a delete inside it, left out at an earlier
        // sync) is shown, not dropped: a row held back with no buttons
        // that names what it waits on. Engine keeps the folder, and the
        // record keeps it as it was (a refusal answers nothing).
        std::vector<EngineUpdateConflict> heldDeletes;
        std::set<std::string> heldKeys;
        for (const auto &del : out.playlistsToDelete) {
            if (!suppressed.count(del.header.key) || declinedThemselves.count(del.header.key)) {
                continue;
            }
            std::string waitsOn;
            for (const auto &dep : del.header.dependsOn) {
                if (!suppressed.count(dep)) {
                    continue;
                }
                std::string what;
                for (const auto &rename : out.playlistsToRename) {
                    if (rename.header.key == dep) {
                        what = "the move of " + quoted(rename.fromPath) + " out of it";
                    }
                }
                for (const auto &inner : out.playlistsToDelete) {
                    if (inner.header.key == dep) {
                        what = "the delete of " + quoted(inner.pathNow.empty() ? inner.path : inner.pathNow);
                    }
                }
                if (!what.empty() && waitsOn.find(what) == std::string::npos) {
                    waitsOn += (waitsOn.empty() ? "" : " and ") + what;
                }
            }
            if (waitsOn.empty()) {
                waitsOn = "a row about what it holds";
            }
            EngineUpdateConflict held;
            held.header = makeHeader(del.header.key, false, true, EngineUpdateReason::BothChanged,
                                     changer() + " deleted this " + (del.folder ? "folder" : "playlist")
                                         + ", which waits on " + waitsOn
                                         + ", left out at an earlier sync; deleting it now would take that along, "
                                           "so "
                                         + catalogDisplayName("engine") + " keeps it while that stays out",
                                     del.header.rekordboxState);
            heldKeys.insert(del.header.key);
            heldDeletes.push_back(std::move(held));
        }
        std::set<std::string> recorded;
        for (const auto &key : suppressed) {
            if (!heldKeys.count(key)) {
                recorded.insert(key);
            }
        }
        record(recorded);
        eachDecidable(out, [&](auto &rows) {
            rows.erase(std::remove_if(rows.begin(), rows.end(),
                                      [&](const auto &row) { return suppressed.count(row.header.key) > 0; }),
                       rows.end());
        });
        for (auto &held : heldDeletes) {
            out.conflicts.push_back(std::move(held));
        }
    }
};

}  // namespace

std::vector<std::size_t> inOrderOfPlaces(const std::vector<std::pair<std::string, std::string>> &adds)
{
    std::unordered_map<std::string, std::size_t> at;
    for (std::size_t i = 0; i < adds.size(); ++i) {
        at.emplace(adds[i].first, i);
    }
    std::vector<std::size_t> out;
    std::vector<bool> placed(adds.size(), false);
    for (std::size_t i = 0; i < adds.size(); ++i) {
        // Back to the first one not placed yet, then forward again.
        std::vector<std::size_t> chain;
        for (std::size_t next = i; !placed[next];) {
            placed[next] = true;
            chain.push_back(next);
            const auto before = at.find(adds[next].second);
            if (before == at.end()) {
                break;
            }
            next = before->second;
        }
        out.insert(out.end(), chain.rbegin(), chain.rend());
    }
    return out;
}

bool EngineUpdateProposal::empty() const
{
    return playlistsToCreate.empty() && tracksToAdd.empty() && playlistsToRename.empty() && membership.empty()
        && metadataToEngine.empty() && cuesToEngine.empty() && playlistsToDelete.empty() && tracksToRemove.empty()
        && restoresToRekordbox.empty() && cuesToRekordbox.empty() && conflicts.empty();
}

bool EngineUpdateProposal::onlyCues() const
{
    if (empty()) {
        return false;
    }
    const bool cueConflictsOnly = std::all_of(conflicts.begin(), conflicts.end(), [](const EngineUpdateConflict &c) {
        return c.header.key.rfind("cue:", 0) == 0;
    });
    return cueConflictsOnly && playlistsToCreate.empty() && tracksToAdd.empty() && playlistsToRename.empty()
        && membership.empty() && metadataToEngine.empty() && playlistsToDelete.empty() && tracksToRemove.empty()
        && restoresToRekordbox.empty();
}

EngineUpdateProposal EngineUpdatePlanner::plan(const EngineUpdateInput &input)
{
    return Planner(input).run();
}

std::string pathAfterRenames(std::string path, const std::vector<std::pair<std::string, std::string>> &renames)
{
    for (const auto &[from, to] : renames) {
        if (path == from) {
            path = to;
        } else if (path.size() > from.size() && path.compare(0, from.size(), from) == 0 && path[from.size()] == '/') {
            path = to + path.substr(from.size());
        }
    }
    return path;
}

std::string engineUpdateStateHash(std::string_view canonicalState)
{
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char c : canonicalState) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

}  // namespace seabass::domain
