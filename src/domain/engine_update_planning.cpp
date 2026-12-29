// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/engine_update_planning.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/unread_cues.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <set>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "domain/engine_cue_translation.hpp"
#include "domain/engine_pad_colours.hpp"
#include "domain/free_pad.hpp"
#include "domain/junk_cue.hpp"
#include "domain/playlist_sync.hpp"
#include "domain/playlists_renamed_here.hpp"
#include "domain/product_names.hpp"
#include "domain/sync_last_check.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

// Where a track is held out of this page for Sync Cue Points (#516): that
// page copies a cue deleted in rekordbox back from Engine DJ, as it cannot
// know it was deleted, so the DJ looks at the row first.
std::string syncCuePointsAdvice(const std::string &engineName)
{
    return "Sync them in Sync Cue Points, and look at the row before saving: Sync Cue Points copies a cue you "
           "deleted in rekordbox back from "
        + engineName + "; delete it in " + engineName + " too if it should go";
}

// What to do about two tracks of almost one name Seabass cannot tell apart
// (#488, #490): where, as infrastructure::paths::RenameTwinWhere says it; a
// Mac opens either name as the same file.
const std::string NotToldWhatToDo =
    "On a Windows or Linux computer, copy the missing file back to its folder, or remove that track in rekordbox. "
    "Then export again from rekordbox and sync";

// Where only OneLibrary could have told (#488 round 4, S3): the stick's
// exportLibrary.db did not open.
const std::string OneLibraryUnread = "OneLibrary on this stick could not be read, and without it Seabass cannot tell";
const std::string OneLibraryUnreadWhatToDo =
    "Export again from rekordbox, so that the stick gets a OneLibrary that opens, and sync again";

std::string parentPath(const std::string &path)
{
    const auto slash = path.rfind('/');  // path-ok: fallback only, where no reader gave titles that spell the path
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string leafName(const std::string &path)
{
    const auto slash = path.rfind('/');  // path-ok: fallback only, where no reader gave titles that spell the path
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

// A pair's export.pdb id, or 0 where it cannot be one.
std::uint32_t pdbIdOf(std::int64_t id)
{
    return id > 0 && id <= static_cast<std::int64_t>(UINT32_MAX) ? static_cast<std::uint32_t>(id) : 0;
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
        out.deletionNotes = in.deletionNotes;
        out.baselineSequence = base ? base->pdbSequence : 0;
        out.currentSequence = in.currentSequence;
        index();
        planTracks();
        planPlaylists();
        planMembership();
        askTracksChildrenGone();
        planMetadata();
        planCues();
        untickWhatNeedsADeletedTrack();
        suppressDeclined();
        untickDeclinedForEither();
        out.declinedBefore = out.declinedSuppressed.size();
        askWhereAuthorUnknown();
        askWhereSeabassAdded();
        holdWhatIsRefused();
        settleWhatWasLeftOpen();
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
    // rekordbox's playlists, as `now` has them: one Seabass renamed or moved
    // that the export still has where it was (#562) under the name Engine
    // and the record have, so nothing of it is a rename and what rekordbox
    // did to it goes into Engine's. Their ids.
    std::vector<PlaylistInfo> rekordboxPlaylists;
    std::set<std::uint32_t> namedAsHere;
    std::map<std::string, const Track *> rByKey;
    std::map<std::string, std::vector<const Track *>> eByKey;
    std::set<std::string> duplicateKeys;
    std::set<std::string> addedKeys;
    // Every rekordbox row of a key, in rekordbox's order.
    std::map<std::string, std::vector<const Track *>> rRowsByKey;
    // #490: keys of EngineUpdateInput::twoTracksKeys whose one Engine row
    // is spelled as none of rekordbox's rows of the key: whose it is is not
    // known, so nothing is planned for it (they are in duplicateKeys too)
    // and planTracks() says why.
    std::set<std::string> notToldKeys;
    // Engine playlist members by Engine path, in Engine's order.
    std::map<std::string, std::vector<std::string>> eMembers;
    std::map<std::string, int> eCount;
    // The same by the playlist's id: two may spell one path.
    std::map<std::int64_t, std::set<std::string>> eMembersById;
    // Whether Engine's node at a path is a folder only by its mark: one
    // Seabass made, with no child yet (#360). A node with children is
    // Engine's own folder, or its playlist with child playlists (#361).
    std::map<std::string, bool> eMarkedFolderAt;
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
    // This plan's renames so far, in order.
    std::vector<RenameStep> renamesInOrder;
    int renameTurns = 0;  // PlaylistRename::turn, conflicts' included
    std::set<std::string> claimedEnginePaths;
    // rekordbox playlist ids the record knows as another item that this
    // one certainly is not (reusedForAnother): the record's item of the
    // id is planned as deleted under its own key, rekordbox's as created.
    std::set<std::uint32_t> idsReused;
    // rekordbox ids refused because their kind changed (kindChanged) or
    // Engine has another playlist spelling their path (twinRefused), and
    // everything inside them: nothing of them is planned to be written.
    std::set<std::uint32_t> refusedIds;
    // Of those, the ones an answer can make (replacedWithItsFolder), and
    // everything inside them.
    std::map<std::uint32_t, std::string> madeByAnAnswer;  // id: the path of the folder that answer makes
    // rekordbox ids whose paired Engine playlist is elsewhere, where nobody
    // can tell whether it is still the same one (pairedElsewhere): with none
    // at their path that is asked. Not where it surely is, or surely is
    // another one's: then the one at their path is the DJ's own (#510).
    std::set<std::uint32_t> mayBeAnother;
    // The member and order items of a recorded playlist refused with its
    // folder: left out because the refusal they depend on is, so the
    // record keeps them as they were (declinedSuppressed's second kind).
    std::set<std::string> heldBack;
    // The member items refused by refuseRowNotTold(), each said once.
    std::set<std::string> refusedNotTold;
    // Cue items left out of their rows because the user declined them.
    std::set<std::string> cueSuppressed;
    // Tracks left out of the one genre question because the user declined
    // them at both their genres (#368).
    std::set<std::string> genreSuppressed;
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

    // Asked at an earlier Sync and left open: nothing recorded decides it
    // (#570), so it is planned as on a stick without a record.
    bool leftOpen(const std::string &itemKeyText) const { return base && isLeftOpen(*base, itemKeyText); }

    // Who made a change the record does not have (RekordboxBaseline::
    // authorUnknown): never rekordbox alone where nothing says so.
    std::string changer() const
    {
        return authorUnknown() ? std::string("rekordbox or an older Seabass") : std::string("rekordbox");
    }

    std::string since() const
    {
        return ", and that is not synced yet";
    }

    // Where Engine has the recorded `b` after this plan's renames so far:
    // only the renames of `b` and of the folders above it in the record,
    // found by id, move it. A top-level "A/B" is not inside folder A, so
    // A's rename leaves it where it is (#324).
    std::string pathAfterRenames(const BaselinePlaylist &b) const
    {
        return domain::pathAfterRenames(b.path, renamesInOrder, movedBy(b));
    }

    // The ids of `b` and of the folders above it in the record.
    std::vector<std::uint32_t> movedBy(const BaselinePlaylist &b) const
    {
        std::vector<std::uint32_t> ids;
        const BaselinePlaylist *at = &b;
        for (std::size_t steps = 0; at && steps <= base->playlists.size(); ++steps) {
            ids.push_back(at->id);
            at = at->parentId != 0 ? base->findPlaylist(at->parentId) : nullptr;
        }
        return ids;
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

    // A rekordbox playlist's own titles, found by its id, where the reader
    // gave them: two playlists may spell one path, and the path's titles
    // are the first one's (#324). Else the path's.
    std::vector<std::string> titlesOf(const BaselinePlaylist &playlist) const
    {
        const auto own = ownTitles(playlist);
        return own.empty() ? titlesOf(playlist.path) : own;
    }

    // rekordbox's own titles of `playlist`, found by its id, where the
    // reader gave them and they spell its path; else empty.
    std::vector<std::string> ownTitles(const BaselinePlaylist &playlist) const
    {
        for (const auto &info : rekordboxPlaylists) {
            if (info.id == playlist.id && info.path == playlist.path && !info.titles.empty()
                && joined(info.titles, info.titles.size()) == info.path) {
                return info.titles;
            }
        }
        return {};
    }

    // The record's titles of its item `b`, top level first, from the
    // folders above it by id: each title is its path less its folder's and
    // the "/" after it, so a top-level "A/B" is one title (#324). Empty
    // where the record's paths do not nest that way.
    std::vector<std::string> recordedTitles(const BaselinePlaylist &b) const
    {
        return base ? titlesIn(*base, b) : std::vector<std::string>();
    }

    static std::vector<std::string> titlesIn(const RekordboxBaseline &tree, const BaselinePlaylist &b)
    {
        std::vector<const BaselinePlaylist *> chain;
        const BaselinePlaylist *at = &b;
        for (std::size_t steps = 0; at && steps <= tree.playlists.size(); ++steps) {
            chain.push_back(at);
            at = at->parentId != 0 ? tree.findPlaylist(at->parentId) : nullptr;
        }
        if (chain.empty() || at || chain.back()->parentId != 0) {
            return {};
        }
        std::vector<std::string> titles;
        std::string above;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const std::string &path = (*it)->path;
            if (titles.empty()) {
                titles.push_back(path);
            } else if (path.size() > above.size() + 1 && path.compare(0, above.size(), above) == 0
                       && path[above.size()] == '/') {  // path-ok: cuts the record's own path at its folder's, found by id
                titles.push_back(path.substr(above.size() + 1));
            } else {
                return {};
            }
            above = path;
        }
        return titles;
    }

    // The leaf title of the record's `b` and of rekordbox's `r`, each its
    // own (by id), not whichever playlist spells the same path (#324).
    std::string recordedLeaf(const BaselinePlaylist &b) const
    {
        const auto titles = recordedTitles(b);
        return titles.empty() ? leafOf(b.path) : titles.back();
    }

    std::string ownLeaf(const BaselinePlaylist &r) const
    {
        const auto titles = ownTitles(r);
        return titles.empty() ? leafOf(r.path) : titles.back();
    }

    // Engine's one playlist at `r`'s path when it is certainly another
    // playlist: both sides' titles known, spelling the path, and not the
    // same, and rekordbox has or had a playlist with Engine's titles
    // (#324). A top-level "A/B" is not B inside folder A. Without such a
    // playlist, Engine's is rekordbox's own: Seabass 1.0.0 to 1.0.5 wrote
    // a top-level "A/B" as B inside a folder A.
    const EnginePlaylistInfo *engineTwinOf(const BaselinePlaylist &r) const
    {
        const EnginePlaylistInfo *twin = titledOtherAt(r);
        return twin && rekordboxHasOrHad(twin->titles) ? twin : nullptr;
    }

    // Whether rekordbox has a playlist with these titles, or the record
    // holds one, by its own titles (never by the path they spell).
    bool rekordboxHasOrHad(const std::vector<std::string> &titles) const
    {
        for (const auto &info : rekordboxPlaylists) {
            if (info.titles == titles) {
                return true;
            }
        }
        if (base) {
            for (const auto &b : base->playlists) {
                if (recordedTitles(b) == titles) {
                    return true;
                }
            }
        }
        return false;
    }

    // Engine's one playlist at `r`'s path when its titles, spelling the
    // path, are not rekordbox's own for `r`.
    const EnginePlaylistInfo *titledOtherAt(const BaselinePlaylist &r) const
    {
        if (countAt(r.path) != 1) {
            return nullptr;
        }
        const auto own = ownTitles(r);
        if (own.empty()) {
            return nullptr;
        }
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.path == r.path && !playlist.titles.empty()
                && joined(playlist.titles, playlist.titles.size()) == r.path && playlist.titles != own) {
                return &playlist;
            }
        }
        return nullptr;
    }

    // Engine's one node at the path `b` was recorded at, when its titles
    // are not the recorded ones (#324): another playlist the DJ made, or
    // `b` itself as Seabass 1.0.0 to 1.0.5 wrote it.
    const EnginePlaylistInfo *titledOtherThanRecorded(const BaselinePlaylist &b) const
    {
        const auto was = recordedTitles(b);
        if (was.empty() || countAt(b.path) != 1) {
            return nullptr;
        }
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.path == b.path && !playlist.titles.empty()
                && joined(playlist.titles, playlist.titles.size()) == b.path && playlist.titles != was) {
                return &playlist;
            }
        }
        return nullptr;
    }

    // How many playlists Engine has at the path `b` was recorded at that
    // may be `b`: none when its one there is recorded as another item, by
    // its titles (#324), since then Engine has lost `b`.
    int countOf(const BaselinePlaylist &b) const
    {
        const EnginePlaylistInfo *other = titledOtherThanRecorded(b);
        const BaselinePlaylist *its = other ? recordedAs(*other) : nullptr;
        return its && its != &b ? 0 : countAt(b.path);
    }

    // Engine's playlist at a path it has once; 0 when its id is not known.
    std::int64_t engineIdAt(const std::string &path) const
    {
        if (countAt(path) != 1) {
            return 0;
        }
        const auto at = std::find_if(in.enginePlaylists.begin(), in.enginePlaylists.end(),
                                     [&](const EnginePlaylistInfo &playlist) { return playlist.path == path; });
        return at == in.enginePlaylists.end() ? 0 : at->id;
    }

    // The record's item that Engine's `playlist` is: by its titles where
    // Engine gave them, so of two recorded items spelling one path the
    // right one (#324); by the path where either side lacks titles.
    const BaselinePlaylist *recordedAs(const EnginePlaylistInfo &playlist) const
    {
        if (!base) {
            return nullptr;
        }
        if (playlist.titles.empty() || joined(playlist.titles, playlist.titles.size()) != playlist.path) {
            return base->findPlaylistByPath(playlist.path);
        }
        bool unknown = false;
        for (const auto &b : base->playlists) {
            if (b.path != playlist.path) {
                continue;
            }
            const auto titles = recordedTitles(b);
            if (titles == playlist.titles) {
                return &b;
            }
            unknown = unknown || titles.empty();
        }
        return unknown ? base->findPlaylistByPath(playlist.path) : nullptr;
    }

    // The recorded item Engine's one playlist at `r`'s path is, where that
    // is another one than `r` which rekordbox now has somewhere else: it
    // moved away and `r` came to its place. Null for `r`'s own.
    const BaselinePlaylist *occupantOf(const BaselinePlaylist &r) const
    {
        if (!base || countAt(r.path) != 1) {
            return nullptr;
        }
        const auto elsewhere = [&](const BaselinePlaylist &was) {
            const BaselinePlaylist *moved = now.findPlaylist(was.id);
            return was.id != r.id && moved && moved->path != r.path && moved->folder == was.folder;
        };
        if (const BaselinePlaylist *own = base->findPlaylist(r.id); own && own->path == r.path) {
            // Seabass up to the #457 fix also recorded a new one there while
            // Engine's was still the other: then it is the other one's.
            const auto other = std::find_if(base->playlists.begin(), base->playlists.end(), [&](const BaselinePlaylist &was) {
                return was.path == r.path && elsewhere(was) && recordedTitles(was) == recordedTitles(*own);
            });
            return other == base->playlists.end() ? nullptr : &*other;
        }
        const auto there = std::find_if(in.enginePlaylists.begin(), in.enginePlaylists.end(),
                                        [&](const EnginePlaylistInfo &playlist) { return playlist.path == r.path; });
        const BaselinePlaylist *was = there == in.enginePlaylists.end() ? nullptr : recordedAs(*there);
        return was && !engineTwinOf(r) && elsewhere(*was) ? was : nullptr;
    }

    // Engine's playlist at `r`'s path is `was`, which this plan leaves
    // there: whether it is to be kept from `r`. It is where it holds more of
    // the other one's than of this, and where a row about the other one is
    // open and it holds no more of this. Of playlists that went round among
    // each other's places, all are or none: half of a swap mixes them.
    bool keptFrom(const BaselinePlaylist &r, const BaselinePlaylist &was) const
    {
        const auto heavier = [&](const BaselinePlaylist &here, const BaselinePlaylist &other) {
            return heldOfEngines(here.path, other) > heldOfEngines(here.path, here);
        };
        const BaselinePlaylist &moved = *now.findPlaylist(was.id);
        if (heavier(r, moved)) {
            return true;
        }
        bool any = false;
        std::set<std::uint32_t> seen;
        const BaselinePlaylist *at = &r;
        while (at && seen.insert(at->id).second) {
            const BaselinePlaylist *there = occupantOf(*at);
            const BaselinePlaylist *next = there ? now.findPlaylist(there->id) : nullptr;
            any = any || (next && heavier(*at, *next));
            at = next;
        }
        if (at) {
            return any;
        }
        const std::string row = playlistItemKey(was.id);
        const bool open = refusedIds.count(was.id)
            || std::any_of(out.conflicts.begin(), out.conflicts.end(),
                           [&](const EngineUpdateConflict &conflict) { return conflict.header.key == row; });
        return open && heldOfEngines(r.path, moved) >= heldOfEngines(r.path, r);
    }

    // How much of what Engine has at `path` rekordbox's `r` holds: tracks,
    // and playlists directly inside by name.
    std::size_t heldOfEngines(const std::string &path, const BaselinePlaylist &r) const
    {
        std::set<std::string> tracks;
        if (const auto at = eMembers.find(path); at != eMembers.end()) {
            tracks.insert(at->second.begin(), at->second.end());
        }
        std::set<std::string> inside;
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.titles.size() > 1 && joined(playlist.titles, playlist.titles.size() - 1) == path) {
                inside.insert(playlist.titles.back());
            }
        }
        std::size_t held = 0;
        for (const auto &member : std::set<std::string>(r.members.begin(), r.members.end())) {
            held += tracks.count(member);
        }
        for (const auto &playlist : now.playlists) {
            held += playlist.parentId == r.id ? inside.count(ownLeaf(playlist)) : 0;
        }
        return held;
    }

    // How a place reads: "at the top level", or inside its folder.
    static std::string placeOf(const std::vector<std::string> &titles)
    {
        return titles.size() < 2 ? std::string("at the top level")
                                 : "inside " + quoted(joined(titles, titles.size() - 1));
    }

    // Engine's own titles of its playlist at `path`, from its read; empty
    // when it has none there or its titles do not spell the path. A
    // playlist that holds tracks and has children reads as a folder, so it
    // gets none and the writer falls back to the path. Also empty when a
    // rename of this sync lands on `path` or above it: after it Engine may
    // hold a twin spelling the same path, and titles would pick the wrong
    // one where the path alone is refused as ambiguous.
    std::vector<std::string> engineTitlesAt(const std::string &path) const
    {
        for (const auto &rename : out.playlistsToRename) {
            if (path == rename.toPath || isInside(path, rename.toPath)) {  // path-ok: errs towards no titles, so the writer goes by the path and refuses a twin
                return {};
            }
        }
        for (const auto &playlist : in.enginePlaylists) {
            if (playlist.path == path && !playlist.folder && !playlist.titles.empty()
                && joined(playlist.titles, playlist.titles.size()) == path) {
                return playlist.titles;
            }
        }
        return {};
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

    // Of one playlist by its own titles: another may spell its path (#324).
    std::string parentOf(const BaselinePlaylist &playlist) const
    {
        const auto titles = titlesOf(playlist);
        return titles.empty() ? parentPath(playlist.path) : joined(titles, titles.size() - 1);
    }

    std::string leafOf(const std::string &path) const
    {
        const auto titles = titlesOf(path);
        return titles.empty() ? leafName(path) : titles.back();
    }

    void nameWhatSeabassRenamed()
    {
        rekordboxPlaylists = in.rekordboxPlaylists;
        if (!base) {
            return;
        }
        // Not one that Engine has back under rekordbox's name.
        std::set<std::string> inEngine;
        for (const auto &playlist : in.enginePlaylists) {
            inEngine.insert(playlist.path);
        }
        std::set<std::uint32_t> back;
        for (const auto &playlist : now.playlists) {
            const BaselinePlaylist *b = base->findPlaylist(playlist.id);
            if (b && inEngine.count(playlist.path) && !inEngine.count(b->path)) {
                back.insert(playlist.id);
                if (keepsNameOfBefore(now, *base, playlist.id) || nameUnsure(now, *base, playlist.id)) {
                    out.namedBack.push_back(playlistItemKey(playlist.id));
                }
            } else if (asksAboutName(now, *base, playlist.id)) {
                back.insert(playlist.id);
            }
        }
        namedAsHere = nameAsHere(now, *base, back);
        if (namedAsHere.empty()) {
            return;
        }
        std::map<std::uint32_t, std::size_t> infoAt;
        for (std::size_t i = 0; i < rekordboxPlaylists.size(); ++i) {
            infoAt.emplace(rekordboxPlaylists[i].id, i);
        }
        const bool titles = std::any_of(rekordboxPlaylists.begin(), rekordboxPlaylists.end(),
                                        [](const PlaylistInfo &info) { return !info.titles.empty(); });
        for (const auto &playlist : now.playlists) {
            const auto [at, fresh] = infoAt.emplace(playlist.id, rekordboxPlaylists.size());
            if (fresh) {
                rekordboxPlaylists.emplace_back();  // a folder Seabass made
                rekordboxPlaylists.back().id = playlist.id;
                rekordboxPlaylists.back().folder = playlist.folder;
            }
            PlaylistInfo &info = rekordboxPlaylists[at->second];
            if (!fresh && info.path == playlist.path && info.parentId == playlist.parentId) {
                continue;
            }
            info.path = playlist.path;
            info.parentId = playlist.parentId;
            info.name = titleOf(now, playlist);
            info.titles = titles ? titlesIn(now, playlist) : std::vector<std::string>();
        }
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
        nameWhatSeabassRenamed();
        for (const auto &track : in.rekordbox) {
            const std::string key = keyOf(track);
            if (!key.empty()) {
                rByKey.emplace(key, &track);  // two rows for one file: the first, as the baseline does
                rRowsByKey[key].push_back(&track);
            }
        }

        // Pairing: matchTracks within one stick, then the rekordbox row's
        // key, so a row paired by name still lands on its partner.
        std::map<const Track *, std::string> pairedKey;
        for (const auto &[r, e] : matchTracks(in.rekordbox, engine, MatchScope::OneStick, in.stickFiles)) {
            const std::string key = keyOf(*r);
            // Not by name where the paths are two files of one key (#474).
            if (in.stickFiles && in.stickFiles->pathKey && keyOf(*e) != key
                && in.stickFiles->pathKey(r->filePath) == in.stickFiles->pathKey(e->filePath)) {
                continue;
            }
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
        // Held back everywhere, as two rows of one file are.
        duplicateKeys.insert(in.unsureKeys.begin(), in.unsureKeys.end());
        // #490: where one library lists two tracks of a key, Engine's one row
        // of it is paired with rekordbox's row spelled as it (spelledAs()),
        // never with whichever rekordbox lists first: a rating, comment, cue,
        // grid or waveform of the one track would otherwise go onto the
        // other's row, or back. Spelled as none of them, it may be either's:
        // nothing is planned for the key. Engine without a row of it, the
        // row it gets is the track whose file is there (#488 M1), so the
        // add, and every playlist it is put in, is that track's.
        for (const auto &key : in.twoTracksKeys) {
            const auto rows = rRowsByKey.find(key);
            const auto eRows = eByKey.find(key);
            if (rows == rRowsByKey.end() || duplicateKeys.count(key)) {
                continue;
            }
            std::vector<std::string> paths;
            for (const Track *track : rows->second) {
                paths.push_back(relativeOf(track->filePath));
            }
            if (eRows == eByKey.end()) {
                std::vector<std::size_t> there;
                for (std::size_t i = 0; i < paths.size() && in.fileExists; ++i) {
                    if (in.fileExists(paths[i])) {
                        there.push_back(i);
                    }
                }
                if (there.size() == 1) {
                    rByKey[key] = rows->second[there.front()];
                }
                continue;
            }
            if (eRows->second.size() != 1) {
                continue;
            }
            // Only a row of the key's own can be spelled as one of its
            // tracks: one paired by name with the track that lost its file
            // is another file, whose accents may still look alike (#488
            // round 4, M1).
            const Track *engineRow = eRows->second.front();
            const bool ownKey = keyOf(*engineRow) == key;
            if (const auto same = ownKey ? spelledAs(paths, relativeOf(engineRow->filePath)) : std::nullopt) {
                rByKey[key] = rows->second[*same];
            } else {
                notToldKeys.insert(key);
                duplicateKeys.insert(key);
            }
        }

        // rekordbox's titles first: a create spells rekordbox's path.
        for (const auto &playlist : rekordboxPlaylists) {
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
            eMarkedFolderAt[playlist.path] =
                eMarkedFolderAt[playlist.path] || (playlist.folder && !playlist.hasChildren);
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
                eMembersById[membership.playlistId].insert(it->second);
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

            if (notToldKeys.count(key)) {
                EngineUpdateConflict conflict;
                const std::string why = in.oneLibraryUnreadKeys.count(key)
                    ? OneLibraryUnread + " whether " + engineName
                        + "'s entry of almost this file name is this track. Nothing is copied to that entry or from "
                          "it. "
                        + OneLibraryUnreadWhatToDo
                    : "The stick lists two tracks with almost this file name, and Seabass cannot tell which of them "
                        + engineName + "'s only entry is. Nothing is copied to that entry or from it. " + NotToldWhatToDo;
                conflict.header =
                    makeHeader(itemKeyText, false, true, EngineUpdateReason::FilesNotTold, why, state);
                conflict.pathKey = key;
                out.conflicts.push_back(std::move(conflict));
                continue;
            }
            if (in.unsureKeys.count(key)) {
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::FilesNotTold,
                                             "This stick may have two files with almost this name, and Seabass "
                                             "cannot tell which of them rekordbox and "
                                                 + engineName
                                                 + " mean. The track stays as it is. Give one of the files another "
                                                   "name, export again from rekordbox and sync then",
                                             state);
                conflict.pathKey = key;
                out.conflicts.push_back(std::move(conflict));
                continue;
            }
            if (duplicateKeys.count(key)) {
                const auto &rows = eByKey.at(key);
                const bool maybeTwoTracks = std::any_of(rows.begin(), rows.end(), [&rows](const Track *row) {
                    return accentsWrittenOtherwise(rows.front()->filePath, row->filePath);
                });
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::DuplicateEngineRows,
                                             engineName + " lists "
                                                 + (maybeTwoTracks
                                                        ? std::to_string(rows.size())
                                                              + " tracks with almost this file name, and Seabass cannot "
                                                                "tell whether they are one track. If one of them is "
                                                                "missing its file, settle that in Library Health and "
                                                                "Save. If it is one track listed twice, use Clean Up. "
                                                                "Then sync again"
                                                        : "this file " + std::to_string(rows.size())
                                                              + " times: Clean Up first"),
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
                const auto deletedAt = in.deletedBefore.find(relativeOf(r->filePath));
                const DeletedBefore *deleted = deletedAt == in.deletedBefore.end() ? nullptr : &deletedAt->second;
                // Deleted in Seabass, Engine lacks it for that reason,
                // whatever an older record says.
                if (base && b && !(deleted && deleted->sure)) {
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
                if (deleted) {
                    // Without a day it may only have been left out of a Sync
                    // (settleLostDeletions).
                    const bool dated = !deleted->day.empty();
                    const std::string when = dated ? " on " + deleted->day : " in an earlier Sync";
                    add.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::DeletedBefore,
                                            (deleted->sure ? (dated ? "You deleted this track" + when
                                                                          + ". rekordbox has exported it again."
                                                                    : "You deleted this track or left it out" + when + ".")
                                                           : std::string(dated ? "You deleted" : "You deleted or left out")
                                                                 + " a track with this "
                                                                 + (deleted->elsewhere ? "artist and title" : "file name") + when
                                                                 + ". Seabass cannot tell whether this is the same one.")
                                                + " Tick it to have it in " + engineName + ".",
                                            state);
                } else if (in.deletionNotes != DeletionNotes::Known) {
                    add.header = makeHeader(itemKeyText, false, false, EngineUpdateReason::DeletionsUnread,
                                            "Seabass could not read which tracks you deleted on this stick, and this may "
                                            "be one of them. Tick it to have it in "
                                                + engineName + ".",
                                            state);
                } else if (base) {
                    add.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::RekordboxAdded,
                                            changer() + " added this track" + since(), state);
                } else {
                    add.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::NoBaselineAddition,
                                            "No earlier record of this stick: rekordbox lists this track and "
                                                + engineName + " does not",
                                            state);
                }
                // An artist, album or key (#506) or a cover (#508) export.pdb
                // could not read would be missing from Engine's new row for
                // good: no later Sync compares those. Offered, unticked,
                // saying so.
                if (r->namesUnread || r->artworkUnread) {
                    std::string &text = add.header.reasonText;
                    // A text that says "Tick it" already gets no second one.
                    const bool saysTick = text.find("Tick it") != std::string::npos;
                    text += (!text.empty() && text.back() == '.' ? " " : ". ");
                    if (!r->namesUnread) {
                        text += "Its cover could not be read from export.pdb, so " + engineName
                            + " would get it without one, and no later Sync puts it in.";
                    } else {
                        text += std::string("Its title, artist, album or key")
                            + (r->artworkUnread ? " and its cover" : "") + " could not be read from export.pdb, so "
                            + engineName + " would get it without them, and no later Sync puts them in.";
                    }
                    text += std::string(" Export your library from rekordbox again")
                        + (saysTick ? "." : ", or tick it to add it as it is.");
                    add.header.checkedByDefault = false;
                } else if (r->commentUnread) {
                    // A comment that did not read (#508): a later Sync that
                    // reads it offers it, so the add stays as it was, said.
                    std::string &text = add.header.reasonText;
                    text += (!text.empty() && text.back() == '.' ? " " : ". ");
                    text += "Its comment could not be read from export.pdb, so " + engineName
                        + " gets it without one until a later Sync reads it. Export your library from rekordbox "
                          "again to have it now.";
                }
                addedKeys.insert(key);
                out.tracksToAdd.push_back(std::move(add));
                continue;
            }

            // Engine lists it, rekordbox does not.
            // A removal, or a question offering one, unless export.pdb
            // holds track entries the read left out (#508): this may be
            // one of them, and a removal would be ticked on the strength
            // of a damaged file. Engine's own tracks stay as they are said.
            const bool noRecordOfIt = !base || (!b && leftOpen(itemKeyText));
            const bool removalOffered = !noRecordOfIt ? b != nullptr : [&] {
                const auto importIt = in.enginePdbImportKey.find(e->sourceId);
                return importIt == in.enginePdbImportKey.end() || importIt->second != 0;
            }();
            if (in.rekordboxTracksMissing() && removalOffered) {
                const std::size_t leftOut = in.rekordboxTracksLeftOut;
                EngineOwnItem kept;
                kept.engine = *e;
                kept.header = makeHeader(
                    itemKeyText, false, false, EngineUpdateReason::EngineOwn,
                    "rekordbox does not list this track now, but "
                        + (in.rekordboxTracksUncounted
                               ? std::string("some tracks in export.pdb could not be read, and this may be one of them")
                               : leftOut == 1 ? std::string("1 track in export.pdb could not be read, and this may be it")
                                        : std::to_string(leftOut)
                                              + " tracks in export.pdb could not be read, and this may be one of them")
                        + ". Seabass removes no track while one is missing. Export your library from rekordbox again.",
                    state);
                out.engineOwnKept.push_back(std::move(kept));
                continue;
            }
            TrackToRemove remove;
            remove.engine = *e;
            remove.pathKey = key;
            remove.playlistCount = static_cast<int>(e->playlists.size());
            if (!noRecordOfIt) {
                const auto apart = in.recordedApartKeys.find(key);
                const bool recordedApart = apart != in.recordedApartKeys.end();
                // It may be one file: then this row is Engine's only one of it.
                const bool otherOnlyInRekordbox = recordedApart
                    && std::any_of(in.recordedApartKeys.begin(), in.recordedApartKeys.end(), [&](const auto &other) {
                           return other.second == apart->second && other.first != key && rByKey.count(other.first)
                               && !eByKey.count(other.first);
                       });
                if (b && (recordedApart || in.recordUnsureKeys.count(key))) {
                    remove.header = makeHeader(itemKeyText, true, false, EngineUpdateReason::RecordedFileUnsure,
                                               "Remove it from " + engineName, state);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::RecordedFileUnsure,
                                                 recordedApart
                                                     ? std::string("rekordbox no longer lists this track. When Seabass "
                                                                   "last recorded the stick, it was one of two tracks "
                                                                   "with almost the same file name, and the stick no "
                                                                   "longer has both files. ")
                                                         + (otherOnlyInRekordbox
                                                                ? "rekordbox still lists the other one. If both are "
                                                                  "the same file, this is "
                                                                      + engineName
                                                                      + "'s only entry for it: then keep it"
                                                                : "Remove it if you no longer want it, or keep it")
                                                     : changer() + " removed a track with almost this file name" + since()
                                                           + ". Seabass cannot tell whether it was this one",
                                                 state);
                    conflict.pathKey = key;
                    conflict.rekordboxSide = "Remove this track from " + engineName;
                    conflict.engineSide = "Keep it in " + engineName;
                    conflict.rekordboxChoice.emplace_back(std::move(remove));
                    out.conflicts.push_back(std::move(conflict));
                } else if (b) {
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
        // Just where it was before Seabass renamed it: the same (#562).
        if (keepsNameOfBefore(now, *base, r.id)) {
            return false;
        }
        // A member that did not read may be any of `b`'s, so `r` may hold
        // what `b` held (#508): the same playlist renamed, as it reads.
        if (in.rekordboxTracksMissing()) {
            return false;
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
            if (insideCounts && b.folder && engineBelow(playlist, b.path)) {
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
        return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/';  // path-ok: callers go by titles where known (below); this is the fallback without them
    }

    // Whether the playlist spelled by `titles` at `path` sits below
    // `folder`: by its titles where they spell the path, since a title may
    // hold a "/" and a top-level "A/B" is not inside folder A (#324). Else
    // by the path.
    static bool below(const std::vector<std::string> &titles, const std::string &path, const std::string &folder)
    {
        if (titles.empty() || joined(titles, titles.size()) != path) {
            return isInside(path, folder);
        }
        for (std::size_t k = 1; k < titles.size(); ++k) {
            if (joined(titles, k) == folder) {
                return true;
            }
        }
        return false;
    }

    static bool engineBelow(const EnginePlaylistInfo &playlist, const std::string &folder)
    {
        return below(playlist.titles, playlist.path, folder);
    }

    // Engine's `playlist` and each folder above it, nearest first, up to
    // but not including `folder`, which it sits below (engineBelow).
    static std::vector<std::string> pathsBelow(const EnginePlaylistInfo &playlist, const std::string &folder)
    {
        std::vector<std::string> paths;
        if (!playlist.titles.empty() && joined(playlist.titles, playlist.titles.size()) == playlist.path) {
            for (std::size_t k = playlist.titles.size(); k > 0 && joined(playlist.titles, k) != folder; --k) {
                paths.push_back(joined(playlist.titles, k));
            }
            return paths;
        }
        for (std::string at = playlist.path; at.size() > folder.size(); at = parentPath(at)) {
            paths.push_back(at);
        }
        return paths;
    }

    // Whether everything Engine holds inside the recorded folder `b` is a
    // recorded item rekordbox deleted or moved out of `b`, whose delete or
    // move this plan offers.
    bool holdsOnlyWhatRekordboxTookOut(const BaselinePlaylist &b, const std::set<std::string> &rekordboxPaths,
                                       const std::set<std::uint32_t> &rekordboxIds) const
    {
        bool any = false;
        for (const auto &playlist : in.enginePlaylists) {
            if (!engineBelow(playlist, b.path)) {
                continue;
            }
            const BaselinePlaylist *recordedThere = recordedAs(playlist);
            if (!recordedThere || rekordboxPaths.count(playlist.path)) {
                return false;
            }
            if (rekordboxIds.count(recordedThere->id)) {
                const BaselinePlaylist *moved = now.findPlaylist(recordedThere->id);
                if (!moved || moved->folder != recordedThere->folder || moved->path == b.path
                    || below(titlesOf(*moved), moved->path, b.path) || engineTwinOf(*moved)) {
                    return false;  // still inside, not that item any more, or its move refused (twinRefused)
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
        const std::string parent = parentOf(r);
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

    // The old item of a reused id whose new item rekordbox's path pairs
    // with something else first (Engine's playlist at that path, or the
    // group of rekordbox playlists sharing it), so no create is planned
    // for it (#126): certain and a plain delete is enough to offer the
    // old item's delete under the plan's own key.
    bool reusedBeforeThePath(const BaselinePlaylist *b, const BaselinePlaylist &r,
                             const std::set<std::string> &rekordboxPaths) const
    {
        return b && b->path != r.path && certainlyAnother(*b, r) && plainDelete(*b, rekordboxPaths);
    }

    // Whether the record declines `pathKey` as a member of playlist `id`.
    bool declinedMemberOf(std::uint32_t id, const std::string &pathKey) const
    {
        return base && base->declined.count(memberItemKey(id, pathKey)) > 0;
    }

    // The item was left out, and rekordbox's state of it is still that one.
    bool declinedNow(const std::string &key, const std::string &state) const
    {
        if (!base || declinedForTheOldItem(key)) {
            return false;
        }
        const auto it = base->declined.find(key);
        return it != base->declined.end() && it->second == state;
    }

    static std::string orderStateOf(const std::vector<std::string> &members)
    {
        std::string state = "order:";
        for (const auto &key : members) {
            state += key + '\n';
        }
        return state;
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
                                         + quoted(enginePath) + ": rename one in " + engineName + " first",
                                     state);
        // A refusal: no buttons, the reason says what to do.
        out.conflicts.push_back(std::move(conflict));
    }

    // #324: Engine's one playlist at `r`'s path is another one, by the
    // titles, and no rename of this plan moves it away first. Engine's
    // changes find a playlist by its path, so writing `r` would take or
    // skip that one: a refusal that says what to do. The record keeps
    // what it had.
    void twinRefused(const BaselinePlaylist &r, const EnginePlaylistInfo &twin, const std::string &state,
                     const std::vector<std::string> &parentDeps)
    {
        const std::string engineName = catalogDisplayName("engine");
        const auto own = ownTitles(r);
        claimedEnginePaths.insert(r.path);
        EngineUpdateConflict conflict;
        conflict.header = makeHeader(
            playlistItemKey(r.id), false, true, EngineUpdateReason::EnginePathAmbiguous,
            "rekordbox has this " + std::string(r.folder ? "folder" : "playlist") + " " + placeOf(own) + " as "
                + quoted(own.back()) + ", and " + engineName + " has one " + placeOf(twin.titles) + " as "
                + quoted(twin.titles.back()) + ". Both are spelled " + quoted(r.path) + ", which is how "
                + engineName + "'s changes find a playlist, so Seabass does not write this one: rename one of them "
                  "in rekordbox or " + engineName + ", then sync again",
            state, parentDeps);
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
        const std::string parent = parentOf(r);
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
                  "delete it: delete or rename it in " + engineName + ", then sync again";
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
                + ": rename one in " + engineName + " first";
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
        const std::string parent = parentOf(r);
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
        del.engineId = engineIdAt(b.path);
        del.movedBy = movedBy(b);
        del.folder = b.folder;
        if (const auto members = eMembers.find(b.path); members != eMembers.end()) {
            del.engineMembers = static_cast<int>(members->second.size());
            del.members = members->second;
        }
        del.header = makeHeader(reusedPlaylistItemKey(b.id, b.path), true, false, EngineUpdateReason::RekordboxRemoved,
                                "Delete " + quoted(b.path) + " from " + engineName, playlistState(nullptr));
        conflict.rekordboxChoice.emplace_back(std::move(del));
        PlaylistCreate create;
        create.pdbId = r.id;
        create.path = r.path;
        create.titles = titlesOf(r);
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

    // #488: whether the one row Engine has of `key`, or gets by this plan's
    // add (rekordbox's row of the file that is there, index()), may be
    // another track's than the one rekordbox's playlists `ids` hold: one
    // library lists two tracks of the key (EngineUpdateInput::twoTracksKeys),
    // and no rekordbox row of the key in one of them is that row's track
    // (spelledAs()). One the reader gives no playlist id may be in any.
    // Every add into an Engine playlist asks it, the plain rows and every
    // answer's, and the order of the members both hold.
    bool rowNotTold(const std::string &key, const std::set<std::uint32_t> &ids) const
    {
        const Track *row = addedKeys.count(key) ? rByKey.at(key) : engineRow(key);
        const auto rows = rRowsByKey.find(key);
        if (!row || !in.twoTracksKeys.count(key) || rows == rRowsByKey.end()) {
            return false;
        }
        std::vector<std::string> members;
        for (const Track *track : rows->second) {
            if (std::any_of(track->playlists.begin(), track->playlists.end(), [&](const PlaylistMembership &m) {
                    return m.playlistId == 0 || ids.count(m.playlistId);
                })) {
                members.push_back(relativeOf(track->filePath));
            }
        }
        if (members.empty()) {
            return false;
        }
        const auto same = spelledAs(members, relativeOf(row->filePath));
        return !same;
    }

    // Whether Engine's one row of `key` may be another track's than the
    // one rekordbox took out of a playlist (#488 S2): one library lists two
    // tracks of the key, and rekordbox has a row of it not spelled as
    // Engine's. Asked before a remove that is ticked or an answer's.
    bool removeNotTold(const std::string &key) const
    {
        const Track *row = engineRow(key);
        const auto rows = rRowsByKey.find(key);
        if (!row || !in.twoTracksKeys.count(key) || rows == rRowsByKey.end()) {
            return false;
        }
        std::vector<std::string> paths;
        for (const Track *track : rows->second) {
            paths.push_back(relativeOf(track->filePath));
        }
        // Only where the row is certainly the one track rekordbox lists.
        return paths.size() != 1 || !spelledAs(paths, relativeOf(row->filePath));
    }

    // The refusal of that add, or of that remove, once per member item: no
    // buttons, the reason says what to do, and the record keeps the member
    // as it was.
    void refuseRowNotTold(std::uint32_t id, const std::string &path, const std::string &key, const std::string &state,
                          const std::vector<std::string> &deps, bool remove = false)
    {
        const std::string itemKeyText = memberItemKey(id, key);
        heldBack.insert(itemKeyText);
        if (!refusedNotTold.insert(itemKeyText).second) {
            return;
        }
        const std::string engineName = catalogDisplayName("engine");
        EngineUpdateConflict conflict;
        const bool unread = in.oneLibraryUnreadKeys.count(key) > 0;
        const std::string cannotTell =
            unread ? OneLibraryUnread : "The stick lists two tracks with almost this file name, and Seabass cannot tell";
        const std::string what = remove
            ? "rekordbox took this track out of " + quoted(path) + " and " + engineName + "'s still holds it. "
                  + cannotTell + " whether " + engineName + "'s entry is the one taken out, so it stays."
            : "rekordbox's " + quoted(path) + " holds this track and " + engineName + "'s does not. " + cannotTell
                  + (unread ? " whether " + engineName + "'s entry of almost this file name is this track"
                            : " which of them " + engineName + "'s only entry is")
                  + ", so it is not put in.";
        conflict.header = makeHeader(itemKeyText, false, true, EngineUpdateReason::FilesNotTold,
                                     what + " " + (unread ? OneLibraryUnreadWhatToDo : NotToldWhatToDo), state, deps);
        conflict.pathKey = key;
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
                                           const std::set<std::string> &leftOut = {})
    {
        std::vector<EngineUpdateEdit> edits;
        std::string after;
        for (const auto &member : firstOccurrences(r.members)) {
            if (!rByKey.count(member) || duplicateKeys.count(member)
                || (!engineRow(member) && !addedKeys.count(member)) || leftOut.count(member)) {
                continue;
            }
            if (!skip.count(member) && rowNotTold(member, {r.id})) {
                refuseRowNotTold(r.id, path, member, "member:in", deps);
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

    // Whether rekordbox has other tracks, or another order, than the record in
    // `r` or in a playlist somewhere below it.
    bool changedInside(const BaselinePlaylist &r) const
    {
        return std::any_of(now.playlists.begin(), now.playlists.end(), [&](const BaselinePlaylist &playlist) {
            const BaselinePlaylist *at = &playlist;
            std::set<std::uint32_t> seen;
            while (at && at->id != r.id && seen.insert(at->id).second) {
                at = at->parentId != 0 ? now.findPlaylist(at->parentId) : nullptr;
            }
            if (!at || at->id != r.id) {
                return false;
            }
            const BaselinePlaylist *recorded = base ? base->findPlaylist(playlist.id) : nullptr;
            return !recorded || recorded->members != playlist.members;
        });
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
                if (declinedKey.rfind(prefix, 0) == 0 && hash != MemberNotKnown) {
                    if (const auto parsed = parseItemKey(declinedKey)) {
                        held.insert(parsed->pathKey);
                    }
                }
            }
        }
        // A track rekordbox does not list at all, while a track entry is
        // left out, may be that one, in `r` (#508): neither kept nor lost,
        // so not counted.
        if (in.rekordboxTracksMissing()) {
            std::erase_if(held, [&](const std::string &member) { return !rByKey.count(member); });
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

    // The recorded `b` as a text names it beside `r`: where Engine has it
    // after this plan's renames once `r` has its path (#455).
    std::string nameOfOld(const BaselinePlaylist &b, const BaselinePlaylist &r) const
    {
        return b.path == r.path ? pathAfterRenames(b) : b.path;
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
        const std::string old = nameOfOld(b, r);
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
        std::string text = "rekordbox gave " + quoted(old) + "'s id to " + quoted(r.path) + ", which keeps "
            + std::to_string(kept) + " of its " + tracks(held) + ": " + engineName + "'s " + quoted(old)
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
        return text + ". " + quoted(old) + " is not deleted, and this is not asked: a delete would lose what only "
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
        const std::string from = pathAfterRenames(b);
        const std::string old = nameOfOld(b, r);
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
            "rekordbox gave the id of " + quoted(old) + " (" + tracks(heldCount) + ") to " + quoted(r.path) + " ("
                + tracks(rSet.size()) + ", " + std::to_string(kept) + " of them from " + quoted(old)
                + "), so Seabass cannot tell: either rekordbox deleted " + quoted(old) + " and " + quoted(r.path)
                + " is a new playlist, or " + quoted(old) + " was renamed and lost " + tracks(heldCount - kept),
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
            rename.engineId = engineIdAt(b.path);
            rename.toPath = r.path;
            rename.toTitles = titlesOf(r);
            rename.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRenamed,
                                       "Rename " + quoted(from) + " to " + quoted(r.path), state, parentDeps);
            choice.emplace_back(std::move(rename));
            for (const auto &member : em) {
                if (rSet.count(member) || !before.count(member) || !rByKey.count(member)
                    || duplicateKeys.count(member)) {
                    continue;  // kept, Engine's own, or one the plan cannot place
                }
                if (removeNotTold(member)) {
                    refuseRowNotTold(r.id, r.path, member, "member:out", parentDeps, true);
                    continue;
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
            create.titles = titlesOf(r);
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
            del.engineId = engineIdAt(b.path);
            del.movedBy = movedBy(b);
            del.folder = false;
            del.engineMembers = static_cast<int>(em.size());
            del.members.assign(em.begin(), em.end());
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
            // One the record knows under this path is that playlist, whatever
            // it is called in rekordbox now.
            if (playlist.folder || rekordboxPaths.count(playlist.path) || claimedEnginePaths.count(playlist.path)
                || (base && base->findPlaylistByPath(playlist.path))
                || countAt(playlist.path) != 1 || parentOf(playlist.path) != parentOf(r)) {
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
                if (b && b->path != path && countOf(*b) == 1 && !idsReused.count(p->id)) {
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
        std::set<std::uint32_t> groupIds;
        for (const BaselinePlaylist *p : group) {
            groupIds.insert(p->id);
        }

        const std::string count = std::to_string(group.size());
        std::vector<EngineUpdateEdit> choice;
        if (!engineHas) {
            PlaylistCreate create;
            create.pdbId = first.id;
            create.path = path;
            create.titles = titlesOf(first);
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
            if (rowNotTold(member, groupIds)) {
                refuseRowNotTold(first.id, path, member, "member:in:after:" + anchor, parentDeps);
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
        std::string why = "rekordbox has " + count + " playlists spelled " + quoted(leafOf(path)) + " here";
        for (const BaselinePlaylist *p : group) {
            const auto renamed = namedAsHere.count(p->id) ? renamedHere(*base, p->id) : std::nullopt;
            if (renamed && renamed->was.title != ownLeaf(*p)) {
                why = "rekordbox has a playlist " + quoted(leafOf(path)) + ", the name you gave its "
                    + quoted(renamed->was.title) + " in Seabass";
                break;
            }
        }
        conflict.header = makeHeader(key, false, true, EngineUpdateReason::RekordboxPathShared,
                                     why + "; " + engineName + " can hold one at this path", state, parentDeps);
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
        // Open, the record takes none of them, or the next plan would pair
        // one with a playlist Engine does not have (#570). Nor what is in
        // them: a track put into one meanwhile would read as in both, and
        // later as taken out in Engine.
        for (const BaselinePlaylist *p : rest) {
            if (p != &first) {
                conflict.heldWhileOpen.push_back(playlistItemKey(p->id));
            }
            const std::set<std::string> inside = keysInside(p->id);
            conflict.heldWhileOpen.insert(conflict.heldWhileOpen.end(), inside.begin(), inside.end());
        }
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
                // The one Seabass gave the name first (#562): Engine's is it,
                // also where another came to be recorded there.
                const bool one = std::any_of(group.begin(), group.end(), [&](const BaselinePlaylist *p) {
                    return namedAsHere.count(p->id) > 0;
                });
                for (const BaselinePlaylist *p : group) {
                    const BaselinePlaylist *b = base->findPlaylist(p->id);
                    if (b && b->path == path && (!one || namedAsHere.count(p->id))) {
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
            // The record's item of a member's id, when certainly another,
            // is the deletes' below, not a member renamed onto the path
            // (#126).
            if (base) {
                for (const BaselinePlaylist *p : group) {
                    const auto paired = pairedAt.find(path);
                    if ((paired == pairedAt.end() || paired->second != p)
                        && reusedBeforeThePath(base->findPlaylist(p->id), *p, rekordboxPaths)) {
                        idsReused.insert(p->id);
                    }
                }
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
        // A playlist whose path Engine's playlist spells with other titles
        // (engineTwinOf), and everything inside it, is planned after the
        // rest, so every rename that may move Engine's one away is planned
        // by then (#324).
        const auto shadowed = [&](const BaselinePlaylist &p) {
            const BaselinePlaylist *at = &p;
            for (std::size_t steps = 0; at && steps <= now.playlists.size(); ++steps) {
                if (!shared.count(at->path) && engineTwinOf(*at)) {
                    return true;
                }
                at = at->parentId != 0 ? now.findPlaylist(at->parentId) : nullptr;
            }
            return false;
        };
        // Likewise one at the place of another that moved away (occupantOf),
        // and what is inside it: after the one it waits for. Of those that
        // wait for each other none comes first, and each is refused.
        const std::size_t never = now.playlists.size() + 1;
        std::map<std::uint32_t, std::size_t> waits;
        const std::function<std::size_t(const BaselinePlaylist &)> waitsFor = [&](const BaselinePlaylist &p) {
            const auto [known, fresh] = waits.emplace(p.id, never);  // met again below: a ring
            if (!fresh) {
                return known->second;
            }
            std::size_t after = 0;
            if (const auto *folder = p.parentId != 0 ? now.findPlaylist(p.parentId) : nullptr) {
                after = waitsFor(*folder);
            }
            if (const BaselinePlaylist *was = shared.count(p.path) ? nullptr : occupantOf(p)) {
                after = std::max(after, std::min(never, waitsFor(*now.findPlaylist(was->id)) + 1));
            }
            waits[p.id] = after;
            return after;
        };
        std::map<std::size_t, std::pair<bool, std::size_t>> turn;
        for (const std::size_t i : order) {
            turn[i] = {shadowed(now.playlists[i]), waitsFor(now.playlists[i])};
        }
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return turn[a] < turn[b]; });

        // The Engine playlist `r` is paired with (#361), when Engine has it
        // in another folder or under another name. It is that one with the
        // same name at the path the pairing was made for, or with half of
        // r's tracks. Otherwise the id alone says it, which may be another
        // one's by now, and nobody can tell but the person (#510).
        struct Elsewhere
        {
            const EnginePlaylistInfo *list = nullptr;
            bool sameName = true;
            bool sure = true;
            std::string why;  // it is not
        };
        const auto pairedElsewhere = [&](const BaselinePlaylist &r) -> std::optional<Elsewhere> {
            for (const auto &pair : in.tracksChildren) {
                if (pair.folderId != static_cast<std::int64_t>(r.id)) {
                    continue;
                }
                for (const auto &list : in.enginePlaylists) {
                    if (list.id != pair.engineId || list.path == r.path) {
                        continue;
                    }
                    const auto held = eMembers.find(list.path);
                    const std::set<std::string> ours(r.members.begin(), r.members.end());
                    const auto shared = held == eMembers.end()
                        ? 0
                        : std::count_if(ours.begin(), ours.end(), [&](const auto &member) {
                              return std::find(held->second.begin(), held->second.end(), member) != held->second.end();
                          });
                    Elsewhere is{&list};
                    is.sameName = (list.titles.empty() ? leafOf(list.path) : list.titles.back()) == ownLeaf(r);
                    const bool half = !ours.empty() && static_cast<std::size_t>(shared) * 2 >= ours.size();
                    is.sure = is.sameName && (list.path == pair.enginePath || half);
                    if (is.sure) {
                        return is;
                    }
                    // Another one's by now: rekordbox has that playlist too,
                    // there or, by the record, somewhere else. Not one it has
                    // deleted since: Engine's may be `r` under its name.
                    const BaselinePlaylist *recorded = recordedAs(list);
                    const bool another = recorded && recorded->id != r.id && rekordboxIds.count(recorded->id) && !idsReused.count(recorded->id);
                    if (!half && (another || rekordboxPaths.count(list.path))) {
                        continue;
                    }
                    // Nearly the same tracks in the same folder: without a
                    // record that is asked with an answer to choose.
                    if ((!base || leftOpen(playlistItemKey(r.id))) && renameGuess(r, rekordboxPaths) == list.path) {
                        continue;
                    }
                    is.why = !is.sameName ? "it has another name"
                        : ours.empty()    ? "it has no tracks in rekordbox that would show it"
                                          : "fewer than half of the tracks are the same";
                    return is;
                }
            }
            return std::nullopt;
        };

        for (const auto &r : now.playlists) {
            if (const auto elsewhere = pairedElsewhere(r); elsewhere && !elsewhere->sure) {
                mayBeAnother.insert(r.id);
            }
        }

        // #445, by the folder's id and by an unfolded child's.
        std::map<std::uint32_t, UnsureFolder> unsureFolders;
        std::set<std::uint32_t> unsureChildren;
        for (const auto &child : in.tracksChildrenRenamed) {
            if (auto unsure = unsureFolder(child)) {
                if (!child.folded) {
                    unsureChildren.insert(pdbIdOf(child.pair.childId));
                }
                if (!unsure->engineNow.empty()) {
                    claimedEnginePaths.insert(unsure->engineNow);
                }
                unsureFolders.emplace(pdbIdOf(child.pair.folderId), std::move(*unsure));
            }
        }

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
                    if (countOf(*b) > 0) {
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
                    why = "Seabass does not make its folder " + quoted(parentOf(r))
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

            // The child itself, not folded: its folder's row speaks for it.
            if (unsureChildren.count(r.id)) {
                claimedEnginePaths.insert(r.path);
                heldBack.insert(key);
                refusedIds.insert(r.id);
                status[r.id] = st;
                continue;
            }
            if (const auto unsure = unsureFolders.find(r.id); unsure != unsureFolders.end()) {
                claimedEnginePaths.insert(r.path);
                EngineUpdateConflict conflict;
                conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged, unsure->second.text,
                                             state, parentDeps);
                // A refusal: no buttons, the reason says what to do.
                out.conflicts.push_back(std::move(conflict));
                if (b) {
                    // The record keeps its playlist of the id whole, this
                    // one or another that had the id.
                    if (countOf(*b) > 0) {
                        claimedEnginePaths.insert(b->path);
                    }
                    for (const BaselinePlaylist *list : {&r, b}) {
                        for (const auto &member : list->members) {
                            heldBack.insert(memberItemKey(r.id, member));
                        }
                    }
                    heldBack.insert(orderItemKey(r.id));
                }
                // The playlists inside go on where Engine has them in this
                // folder; else they would make it there a second time.
                if (unsure->second.engineAway || countAt(r.path) == 0) {
                    refusedIds.insert(r.id);
                    st.deps.push_back(key);
                }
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
            // Engine's one playlist at the path is another one, by the
            // titles (#324). A new playlist is created once the renames that
            // move Engine's one away have been made, so it depends on them
            // (and the writer stages them first); anything else is refused.
            bool movesAway = false;
            const auto afterItMoved = [&](const BaselinePlaylist &was) {
                const auto moving = movedBy(was);
                for (const auto &step : renamesInOrder) {
                    const std::string by = playlistItemKey(step.pdbId);
                    if (std::find(moving.begin(), moving.end(), step.pdbId) != moving.end()
                        && std::find(parentDeps.begin(), parentDeps.end(), by) == parentDeps.end()) {
                        parentDeps.push_back(by);
                        st.deps.push_back(by);
                    }
                }
                movesAway = true;
            };
            if (const EnginePlaylistInfo *twin = engineTwinOf(r)) {
                const BaselinePlaylist *was = recordedAs(*twin);
                if (!b && was && pathAfterRenames(*was) != r.path) {
                    afterItMoved(*was);
                } else {
                    twinRefused(r, *twin, state, parentDeps);
                    refusedIds.insert(r.id);
                    st.deps.push_back(key);
                    status[r.id] = st;
                    continue;
                }
            }
            // Engine's one playlist at the path is one rekordbox moved away
            // (#455): the same where this plan moves it in Engine too. Where
            // it does not (two that swapped names), and Engine's holds more
            // of the other one's than of this, nothing is written into it.
            if (const BaselinePlaylist *was = occupantOf(r)) {
                const BaselinePlaylist &moved = *now.findPlaylist(was->id);
                if (pathAfterRenames(*was) != r.path) {
                    afterItMoved(*was);
                    if (b && b->path == r.path) {
                        idsReused.insert(r.id);  // recorded there, but as the other one
                        b = nullptr;
                    }
                } else if (keptFrom(r, *was)) {
                    claimedEnginePaths.insert(r.path);
                    if (b && countOf(*b) == 1) {
                        claimedEnginePaths.insert(b->path);
                    }
                    const std::string what = moved.folder ? "folder" : "playlist";
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(
                        key, false, true, EngineUpdateReason::BothChanged,
                        engineName + "'s " + quoted(r.path) + " is the " + what + " that rekordbox now has as "
                            + quoted(moved.path) + ", so Seabass does not write this one into it. "
                            + (countAt(moved.path) > 0
                                   ? engineName + " has a " + quoted(moved.path) + " as well: "
                                       + "give that one another name there first, then give each the name it has "
                                         "in rekordbox, and sync again"
                                   : "Settle the row about " + quoted(moved.path) + " first, then sync again"),
                        state, parentDeps);
                    // A refusal: no buttons, the reason says what to do.
                    out.conflicts.push_back(std::move(conflict));
                    refusedIds.insert(r.id);
                    st.deps.push_back(key);
                    status[r.id] = st;
                    continue;
                }
            }
            bool comesBack = false;
            // What only Engine has inside a folder that moves away goes
            // along with it: not this one either.
            if (const auto *folder = r.parentId != 0 ? now.findPlaylist(r.parentId) : nullptr;
                folder && status[folder->id].created && countAt(folder->path) == 1 && countAt(r.path) == 1
                && engineTitlesAt(r.path).size() != 1) {
                movesAway = true;
                if (b && b->path == r.path) {
                    if (b->parentId == r.parentId || b->folder != r.folder) {
                        // Recorded as the one in there, as above; or an id
                        // that changed kind, which is another one (#124).
                        idsReused.insert(r.id);
                        b = nullptr;
                    } else {
                        comesBack = true;  // it was in the old one: out of there again
                    }
                }
            }
            if (countAt(r.path) == 1 && !movesAway) {
                // Engine's node at the path is an empty folder Seabass
                // made, whose mark reads folder=true (#360), where rekordbox
                // has a playlist: Engine shows it as a folder, which takes
                // no tracks, so nothing is planned into it and nothing of
                // the playlist is dropped silently either; the DJ decides.
                // A node with children (Engine's playlist with child
                // playlists, which reads as a folder, #361) takes the
                // tracks, with tracks of its own or without; so does a
                // marked node that already holds tracks.
                const auto holding = eMembers.find(r.path);
                const bool holdsTracks = holding != eMembers.end() && !holding->second.empty();
                if (!r.folder && eMarkedFolderAt[r.path] && !holdsTracks) {
                    claimedEnginePaths.insert(r.path);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                                 engineName + " has a folder " + quoted(r.path)
                                                     + " where rekordbox has a playlist of the same name, and a folder "
                                                       "takes no tracks, so Seabass does not put them into it; "
                                                       "rename one of the two, then sync again",
                                                 state, parentDeps);
                    // A refusal: no buttons, the reason says what to do.
                    out.conflicts.push_back(std::move(conflict));
                    status[r.id] = st;
                    continue;
                }
                // Engine's playlist at the path is this one; the record's
                // item of the id, when certainly another, is the deletes'
                // below (#126).
                if (reusedBeforeThePath(b, r, rekordboxPaths)) {
                    idsReused.insert(r.id);
                }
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
                if (countOf(*b) == 0 || rekordboxPaths.count(b->path)) {
                    idsReused.insert(r.id);
                    b = nullptr;
                } else if (countOf(*b) == 1) {
                    kindChanged(*b, r, rekordboxPaths, rekordboxIds, state, parentDeps);
                    refusedIds.insert(r.id);
                    st.deps.push_back(key);
                    status[r.id] = st;
                    continue;
                }
            }
            if (b && b->path != r.path && countOf(*b) > 1) {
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
                b && b->path != r.path && countOf(*b) == 1 && parentSt != status.end()
                && parentSt->second.engineLacks && countAt(parentOf(r)) == 0
                && std::find(parentSt->second.deps.begin(), parentSt->second.deps.end(), playlistItemKey(r.parentId))
                       == parentSt->second.deps.end()) {
                const std::string parent = parentOf(r);
                const std::string from = pathAfterRenames(*b);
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
                    + (leafOf(from) != ownLeaf(r) ? " as " + quoted(ownLeaf(r)) : std::string());
                conflict.engineSide = "Leave " + quoted(from) + " where it is in " + engineName;
                PlaylistCreate folder;
                folder.pdbId = r.parentId;
                folder.path = parent;
                // The folder's own titles, from the item in it: another
                // folder may spell the same path (#324).
                folder.titles = titlesOf(r);
                if (!folder.titles.empty()) {
                    folder.titles.pop_back();
                }
                if (joined(folder.titles, folder.titles.size()) != parent) {
                    folder.titles = titlesOf(parent);
                }
                folder.folder = true;
                folder.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxAdded,
                                           "Create " + quoted(parent) + " in " + engineName, state, parentDeps);
                conflict.rekordboxChoice.emplace_back(std::move(folder));
                PlaylistRename move;
                move.pdbId = r.id;
                move.turn = ++renameTurns;
                move.fromPath = from;
                move.engineId = engineIdAt(b->path);
                move.toPath = r.path;
                move.toTitles = titlesOf(r);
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
            // A change of its own: each one's own leaf, by id, as a twin
            // spelling either path is another playlist (#324). Its folder
            // the same one, but Engine's at the folder's new place is
            // another that stays there (#455): it moves by itself then.
            const auto folderSt = r.parentId != 0 ? status.find(r.parentId) : status.end();
            const bool folderStays = folderSt != status.end() && folderSt->second.planMembers && !folderSt->second.created
                && folderSt->second.engineNow == parentOf(r);
            const bool ownChange = b
                && (recordedLeaf(*b) != ownLeaf(r) || b->parentId != r.parentId
                    || (folderStays && pathAfterRenames(*b) != r.path));
            const bool nameAsked = b && ownChange && asksAboutName(now, *base, r.id);
            const bool notedName = b && ownChange && keepsNameOfBefore(now, *base, r.id);
            const bool nameOfBefore = nameAsked || notedName;
            // Any name but the noted one may also be another playlist's.
            const bool unsureWhich = !notedName && b && (b->path != r.path || comesBack) && countOf(*b) == 1 && !b->folder
                && !r.folder && ownChange && membersUnsure(*b, r);
            if (unsureWhich && engineCopyOf(*b).exactlyRecorded) {
                unsureReuse(*b, r, state, parentDeps);
                st.deps.push_back(key);
                status[r.id] = st;
                continue;
            }
            if (b && (b->path != r.path || comesBack) && countOf(*b) == 1) {
                claimedEnginePaths.insert(b->path);
                st.planMembers = true;
                st.engineNow = b->path;
                if (ownChange) {
                    PlaylistRename rename;
                    rename.pdbId = r.id;
                    rename.turn = ++renameTurns;
                    rename.fromPath = pathAfterRenames(*b);
                    rename.engineId = engineIdAt(b->path);
                    rename.toPath = r.path;
                    rename.toTitles = titlesOf(r);
                    std::string why = changer() + " renamed this playlist from " + quoted(b->path) + " to "
                        + quoted(r.path) + since();
                    if (unsureWhich) {
                        why = keptByTheRenameText(*b, r);
                    } else if (comesBack) {
                        why = std::string("rekordbox has this ") + (r.folder ? "folder" : "playlist") + " in the new "
                            + quoted(parentOf(r)) + " now; " + catalogDisplayName("engine") + "'s goes there from "
                            + quoted(parentOf(rename.fromPath));
                    }
                    rename.header = makeHeader(key, true, false, EngineUpdateReason::RekordboxRenamed, why, state,
                                               parentDeps);
                    // Engine's has other titles and no record (#324): the
                    // DJ's own, or this one as 1.0.5 wrote it. Asked, and
                    // its tracks and their order wait for the answer. So is
                    // a name Seabass changed that rekordbox still has as it
                    // was (#562): the export says nothing about it. Or may
                    // say something, after both had the new one.
                    const EnginePlaylistInfo *other = titledOtherThanRecorded(*b);
                    if (other || nameOfBefore) {
                        const std::string what = r.folder ? "folder" : "playlist";
                        const std::string from = rename.fromPath;
                        const std::string waits = changedInside(r)
                            ? ". What else rekordbox changed in it is offered once you have answered and saved"
                            : "";
                        EngineUpdateConflict conflict;
                        conflict.header = makeHeader(
                            key, false, true, EngineUpdateReason::BothChanged,
                            other ? changer() + " renamed the " + what + " " + quoted(recordedLeaf(*b)) + " "
                                    + placeOf(recordedTitles(*b)) + " to " + quoted(r.path) + ", and " + engineName
                                    + " has a " + what + " " + quoted(other->titles.back()) + " " + placeOf(other->titles)
                                    + " that reads the same; Seabass cannot tell whether it is the renamed one or one of "
                                      "your own"
                            : nameAsked
                                ? "You " + std::string(recordedLeaf(*b) == ownLeaf(r) ? "moved" : "renamed") + " this " + what
                                    + " in Seabass to " + quoted(b->path) + ", and rekordbox has it as " + quoted(r.path)
                                    + " now. Seabass cannot tell whether that is its earlier name or a change made there"
                                    + waits
                                  : "You " + std::string(recordedLeaf(*b) == ownLeaf(r) ? "moved" : "renamed") + " this "
                                    + what + " in Seabass to " + quoted(b->path) + "; rekordbox still has it as "
                                    + quoted(r.path) + ". Change it in rekordbox too, and this is not asked again" + waits,
                            state, parentDeps);
                        conflict.rekordboxSide = "Rename " + quoted(from) + " to " + quoted(r.path) + " in "
                            + engineName;
                        conflict.engineSide = "Keep " + quoted(from) + " as it is in " + engineName;
                        conflict.keepDeclines = !other;
                        conflict.rekordboxChoice.emplace_back(std::move(rename));
                        out.conflicts.push_back(std::move(conflict));
                        for (const auto *members : {&b->members, &r.members}) {
                            for (const auto &member : *members) {
                                heldBack.insert(memberItemKey(r.id, member));
                            }
                        }
                        heldBack.insert(orderItemKey(r.id));
                        st.planMembers = false;
                        st.deps.push_back(key);
                        status[r.id] = st;
                        continue;
                    }
                    renamesInOrder.push_back({r.id, rename.fromPath, rename.toPath});
                    out.playlistsToRename.push_back(std::move(rename));
                    st.deps.push_back(key);
                }
                // Otherwise it moves with a renamed parent and needs nothing.
                status[r.id] = st;
                continue;
            }

            // #421: paired with a playlist Engine has in another folder or
            // under another name, and no record says which of the two
            // changed. Created here, or in answer to a row about what is
            // inside it, Engine would have it twice (#510).
            if (const auto elsewhere = pairedElsewhere(r)) {
                const std::string there = quoted(elsewhere->list->path);
                claimedEnginePaths.insert(elsewhere->list->path);
                EngineUpdateConflict conflict;
                const std::string together = elsewhere->sameName ? "move one of the two in Browse, so both are in the same folder"
                    : parentOf(elsewhere->list->path) == parentOf(r)
                    ? "rename one of the two in Browse, so both have the same name"
                    : "move and rename one of the two in Browse, so both have the same name in the same folder";
                conflict.header = makeHeader(
                    key, false, true, EngineUpdateReason::BothChanged,
                    elsewhere->sure ? "rekordbox has this playlist at " + quoted(r.path) + ", " + engineName + " has it at " + there
                            + "; " + together + ". Its tracks stay as they are. Then sync again"
                                    : "rekordbox has this playlist at " + quoted(r.path) + ", and in " + engineName
                            + " the playlist that belonged to it is " + there
                            + ". Seabass cannot tell whether it is still the same playlist: " + elsewhere->why + ". If it is, " + together
                            + "; its tracks stay as they are. Where Browse does not do that, Library Health says what to do in " + engineName
                            + ". If it is another one, make an empty playlist " + quoted(r.path) + " in " + engineName + ". Then sync again",
                    state, parentDeps);
                // A refusal: no buttons, the reason says what to do, and the
                // record keeps the playlist as it was (holdWhatIsRefused()).
                out.conflicts.push_back(std::move(conflict));
                refusedIds.insert(r.id);
                st.deps.push_back(key);
                status[r.id] = st;
                continue;
            }

            PlaylistCreate create;
            create.pdbId = r.id;
            create.path = r.path;
            create.titles = titlesOf(r);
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

            if (!base || leftOpen(key)) {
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
                    rename.fromPath = *guess;  // in r's folder already, so no rename of this plan before it
                    rename.engineId = engineIdAt(*guess);
                    rename.toPath = r.path;
                    rename.toTitles = titlesOf(r);
                    rename.header = makeHeader(key, true, false, EngineUpdateReason::NoBaselineRenameGuess,
                                               "Rename " + quoted(*guess) + " to " + quoted(r.path), state, parentDeps);
                    create.header = makeHeader(key, true, false, EngineUpdateReason::NoBaselineRenameGuess,
                                               "Create " + quoted(r.path) + " beside " + quoted(*guess), state,
                                               parentDeps);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(
                        key, false, true, EngineUpdateReason::NoBaselineRenameGuess,
                        (base ? "No earlier record of this playlist: " : "No earlier record of this stick: ")
                            + engineName + "'s " + quoted(*guess)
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
                    const std::set<std::string> rKeys(r.members.begin(), r.members.end());
                    if (keepOnly(firstOccurrences(r.members), eKeys) != keepOnly(firstOccurrences(eSet), rKeys)) {
                        out.conflicts.back().askedAfter.push_back(orderItemKey(r.id));
                    }
                    st.deps = {key};
                    status[r.id] = st;
                    continue;
                }
            }

            const std::string parent = parentOf(r);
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
                    && countOf(b) > 0) {
                    gone.push_back(&b);
                }
            }
            std::stable_sort(gone.begin(), gone.end(), [](const BaselinePlaylist *a, const BaselinePlaylist *b) {
                return depth(a->path) > depth(b->path);
            });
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
                    && countOf(*bp) == 1) {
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
                if (countOf(*b) > 1) {
                    ambiguous(b->id, b->path, state);
                    takenOutAt[b->path] = {playlistItemKey(b->id)};
                    continue;
                }
                // Asked above whether it, or the one it is inside, is another
                // one rekordbox still has: not deleted before that is settled
                // (#510).
                std::string inside;
                const auto asked = std::find_if(in.tracksChildren.begin(), in.tracksChildren.end(), [&](const auto &pair) {
                    if (pair.engineId == 0 || !refusedIds.count(pdbIdOf(pair.folderId))) {
                        return false;
                    }
                    if (pair.engineId == engineIdAt(b->path)) {
                        return true;
                    }
                    const BaselinePlaylist *its = now.findPlaylist(pdbIdOf(pair.folderId));
                    for (const auto &list : in.enginePlaylists) {
                        if (list.id != pair.engineId || !its || list.path == its->path) {
                            continue;
                        }
                        if (std::any_of(in.enginePlaylists.begin(), in.enginePlaylists.end(), [&](const auto &below) {
                                return below.path == b->path && engineBelow(below, list.path);
                            })) {
                            inside = list.path;
                            return true;
                        }
                    }
                    return false;
                });
                if (asked != in.tracksChildren.end()) {
                    const BaselinePlaylist *other = now.findPlaylist(pdbIdOf(asked->folderId));
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                                 changer() + " deleted this playlist, but the one " + engineName + " has at "
                                                     + quoted(inside.empty() ? b->path : inside)
                                                     + (inside.empty() ? "" : ", which it is inside,") + " may be " + quoted(other ? other->path : asked->enginePath)
                                                     + " under another name or in another folder. Settle the question about that one "
                                                       "first, then sync again",
                                                 state);
                    // A refusal: no buttons, the reason says what to do.
                    out.conflicts.push_back(std::move(conflict));
                    takenOutAt[b->path] = {key};
                    continue;
                }
                // Engine's one there has other titles and no record (#324):
                // the DJ is asked, below.
                const EnginePlaylistInfo *other = titledOtherThanRecorded(*b);
                // Everything Engine has below it must go first, by a row of
                // this plan the delete then depends on: unticking that row
                // takes the delete with it, and a row waiting on a conflict
                // holds it (#128). What no row takes out (a playlist made on
                // the player, one rekordbox moved out that no row moves) the
                // delete would take along: a refusal that names it.
                std::vector<std::string> deleteDeps;
                std::vector<std::string> leftInside;
                for (const auto &playlist : in.enginePlaylists) {
                    if (!engineBelow(playlist, b->path)) {
                        continue;
                    }
                    bool takenOut = false;
                    for (const std::string &at : pathsBelow(playlist, b->path)) {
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
                            + (leftInside.size() == 1 ? "it" : "them") + " in " + engineName + " first",
                        state);
                    // A refusal: no buttons, the reason says what to do.
                    out.conflicts.push_back(std::move(conflict));
                    continue;
                }
                PlaylistDelete del;
                del.pdbId = b->id;
                del.path = pathAfterRenames(*b);
                del.pathNow = b->path;
                del.engineId = engineIdAt(b->path);
                del.movedBy = movedBy(*b);
                del.folder = b->folder;
                const auto members = eMembers.find(b->path);
                if (members != eMembers.end()) {
                    del.engineMembers = static_cast<int>(members->second.size());
                    del.members = members->second;
                }
                const std::set<std::string> engineSet = members == eMembers.end()
                    ? std::set<std::string>()
                    : std::set<std::string>(members->second.begin(), members->second.end());
                const std::set<std::string> baseSet(b->members.begin(), b->members.end());
                if (other || (!b->folder && engineSet != baseSet)) {
                    del.header = makeHeader(key, true, false, EngineUpdateReason::BothChanged,
                                            "Delete " + quoted(b->path) + " from " + engineName, state, deleteDeps);
                    EngineUpdateConflict conflict;
                    const std::string what = b->folder ? "folder" : "playlist";
                    conflict.header = makeHeader(key, false, true, EngineUpdateReason::BothChanged,
                                                 other ? changer() + " deleted the " + what + " " + quoted(recordedLeaf(*b)) + " "
                                                             + placeOf(recordedTitles(*b)) + ", and " + engineName + " has a "
                                                             + what + " " + quoted(other->titles.back()) + " "
                                                             + placeOf(other->titles)
                                                             + " that reads the same; Seabass cannot tell whether it is the "
                                                               "deleted one or one of your own"
                                                       : changer() + " deleted this playlist and " + engineName
                                                             + "'s copy changed too since they were last the same",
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

    // A folder whose tracks child Seabass cannot tell (#445).
    struct UnsureFolder
    {
        std::string text;
        std::string engineNow;  // the paired Engine playlist, elsewhere or not
        bool engineAway = false;
    };

    // The question Library Health asks of a renamed child, by the same
    // rule; nullopt where it is the folder's own, or no concern
    // of the pairing's. A recorded one is asked about as a playlist
    // renamed under its id is (#125, membersUnsure): with fewer than half
    // of the recorded tracks it may be another playlist, and the plan
    // would take the others out of Engine's. Not where Engine's playlist
    // holds the same tracks already: nothing is written then.
    std::optional<UnsureFolder> unsureFolder(const RenamedTracksPlaylist &child) const
    {
        const std::uint32_t id = pdbIdOf(child.folded ? child.pair.folderId : child.pair.childId);
        std::vector<std::string> members;
        if (const BaselinePlaylist *list = now.findPlaylist(id)) {
            members = firstOccurrences(list->members);
        }
        std::vector<EngineListAt> lists;
        for (const auto &list : in.enginePlaylists) {
            lists.push_back({list.id, list.path, list.titles.empty() ? leafOf(list.path) : list.titles.back(), list.titles});
        }
        const auto membersOf = [&](std::int64_t list) -> const std::set<std::string> & {
            static const std::set<std::string> none;
            const auto at = eMembersById.find(list);
            return at == eMembersById.end() ? none : at->second;
        };
        const RenamedTracksChild facts = renamedTracksChildIn(
            child.pair, child.folderPath, child.childPath, lists, members.size(),
            [&](std::int64_t list, std::size_t i) { return membersOf(list).count(members[i]) > 0; },
            [&](std::int64_t list) { return membersOf(list).size(); });
        const TracksChildVerdict verdict = judgeRenamedTracksChild(facts);
        const BaselinePlaylist *r = now.findPlaylist(id);
        const BaselinePlaylist *b = child.recorded && base ? base->findPlaylist(id) : nullptr;
        if (child.recorded) {
            if (!b || !r || b->folder) {
                return std::nullopt;
            }
            // Recorded empty, only the name could tell (#456).
            const bool nothingToTell = !child.nameKept && keptOfHeld(*b, *r).second == 0;
            if (!nothingToTell && !membersUnsure(*b, *r)) {
                return std::nullopt;
            }
            const std::set<std::string> has(members.begin(), members.end());
            if (std::any_of(in.enginePlaylists.begin(), in.enginePlaylists.end(), [&](const EnginePlaylistInfo &p) {
                    return p.path == r->path && membersOf(p.id) == has;
                })) {
                return std::nullopt;
            }
        } else if (verdict.is != TracksChildIs::Unsure) {
            return std::nullopt;
        }
        const std::string engineName = catalogDisplayName("engine");
        const std::string list = quoted(b ? b->path : child.pair.enginePath);
        std::string why;
        switch (verdict.why) {
        case TracksChildUnsure::ForeignTracks:
            why = "it holds tracks that " + list + " in " + engineName + " does not";
            break;
        case TracksChildUnsure::NoTracks:
            why = "it holds no tracks that would show it";
            break;
        case TracksChildUnsure::EngineGone:
            why = list + " is not in " + engineName + ", so there is nothing to compare it with";
            break;
        case TracksChildUnsure::Moved:
            why = "the folder, or " + list + " in " + engineName + ", was renamed or moved since";
            break;
        }
        if (child.recorded) {
            const auto [kept, held] = keptOfHeld(*b, *r);
            why = held == 0   ? std::string("Seabass last recorded no tracks for it")
                : held == 1 ? std::string("it does not hold the one track Seabass last recorded for it")
                            : "it holds " + (kept == 0 ? std::string("none") : std::to_string(kept)) + " of the "
                                  + std::to_string(held) + " tracks Seabass last recorded for it";
        }
        const std::string &at = facts.engineMaybe.empty() ? facts.engineNow : facts.engineMaybe;
        const bool away = !at.empty() && at != child.folderPath;
        // What to do there is Browse's. Only where a folder or Engine's
        // playlist has to be renamed first does Library Health say which.
        const std::string given = playlistTracksChildName(child.folderName);
        const std::string own = "If it is a playlist of your own, move it out of the folder in Browse. Then sync again";
        // Engine's own delete stays, whatever the name (#456).
        const bool gone = verdict.why == TracksChildUnsure::EngineGone && at.empty();
        const bool deletedThere = child.recorded && gone;
        // Library Health lists only a child it cannot tell itself.
        const bool listedThere = verdict.is == TracksChildIs::Unsure;
        const std::string next = deletedThere
            ? list + " was deleted in " + engineName + " and stays so. " + own
            : listedThere && (away || (verdict.why == TracksChildUnsure::Moved && at.empty()))
            ? "Library Health says what to rename if it is still that playlist: check the library there. " + own
            : (gone ? "If you want " + list + " in " + engineName : std::string("If it is still that playlist"))
                + ", rename " + quoted(child.childName) + " to " + quoted(given) + " in Browse. " + own;
        return UnsureFolder{"In rekordbox the folder " + quoted(child.folderPath) + " holds " + quoted(child.childName)
                                + ", where Seabass once put the tracks of " + list
                                + ". Seabass cannot tell whether it is still that playlist: " + why
                                + ". So nothing is proposed for it. " + next,
                            facts.engineNow, away};
    }

    // Membership: a three-way merge of each playlist's member set, then of
    // the order of the members both sides keep.
    // #361: a member of Engine's playlist whose "<name> tracks" child is
    // gone from rekordbox's folder. That child was the only place
    // rekordbox showed these tracks, so its loss is no word that Engine's
    // playlist should lose them: each is asked, kept unless the DJ says
    // otherwise, never a remove of its own.
    void askTracksChildrenGone()
    {
        std::set<std::uint32_t> gone;
        for (const auto &pair : in.tracksChildrenGone) {
            if (const std::uint32_t id = pdbIdOf(pair.folderId); id != 0) {
                gone.insert(id);
            }
        }
        if (gone.empty()) {
            return;
        }
        const std::string engineName = catalogDisplayName("engine");
        const auto reasonFor = [&](const std::string &path) {
            const std::string list = quoted(path);
            return "The playlist " + quoted(playlistTracksChildName(leafOf(path))) + " that held the tracks of "
                + list + " in rekordbox is gone: it was deleted, moved out of " + list + " or made a folder. "
                + engineName + " still has this track in " + list + ". Keep it there, or take it out of "
                + engineName + " too.";
        };
        std::vector<MembershipEdit> kept;
        for (auto &edit : out.membership) {
            if (edit.kind != MembershipEdit::Kind::Remove || !gone.count(edit.pdbId)) {
                kept.push_back(std::move(edit));
                continue;
            }
            EngineUpdateConflict conflict;
            conflict.header = edit.header;
            conflict.header.checkedByDefault = false;
            conflict.header.conflict = true;
            conflict.header.reason = EngineUpdateReason::TracksChildGone;
            conflict.header.reasonText = reasonFor(edit.playlistPath);
            const std::string &path = edit.playlistPath;
            conflict.rekordboxSide = "Take it out of " + quoted(path) + " in " + engineName;
            conflict.engineSide = "Keep it in " + quoted(path) + " in " + engineName;
            edit.header.checkedByDefault = true;
            edit.header.conflict = false;
            conflict.rekordboxChoice.emplace_back(std::move(edit));
            out.conflicts.push_back(std::move(conflict));
        }
        out.membership = std::move(kept);
        // Members already asked about (no record to say whose they are):
        // the same question, with the reason that is known.
        for (auto &conflict : out.conflicts) {
            const auto item = parseItemKey(conflict.header.key);
            if (!item || item->kind != ItemKey::Kind::Member || !gone.count(item->playlistId)
                || conflict.header.reason == EngineUpdateReason::TracksChildGone) {
                continue;
            }
            for (const auto &edit : conflict.rekordboxChoice) {
                if (const auto *remove = std::get_if<MembershipEdit>(&edit);
                    remove && remove->kind == MembershipEdit::Kind::Remove) {
                    conflict.header.reason = EngineUpdateReason::TracksChildGone;
                    conflict.header.reasonText = reasonFor(remove->playlistPath);
                    break;
                }
            }
        }
    }

    // Engine's playlist at `r`'s path is not the one the record means: it was
    // made since, as the question about the paired one says (mayBeAnother),
    // and has none of the recorded tracks. They were not taken out of it, so
    // they go in (#510). One the DJ empties again later reads the same: they
    // are offered again.
    bool madeAnew(const BaselinePlaylist &r, const BaselinePlaylist &recorded, const std::set<std::string> &engineHas, bool created) const
    {
        return !created && mayBeAnother.count(r.id) && engineIdAt(r.path) != 0
            && std::none_of(recorded.members.begin(), recorded.members.end(), [&](const auto &key) { return engineHas.count(key) > 0; });
    }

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
            if (bp && !madeAnew(r, *bp, eSet, st.created)) {
                bSet.insert(bp->members.begin(), bp->members.end());
            }

            // The record had this track in the playlist, or another of nearly
            // its name: who changed it since is not known.
            const auto notKnown = [&](const std::string &key) {
                if (!bp || st.created || bSet.count(key)) {
                    return false;
                }
                const auto it = base->declined.find(memberItemKey(r.id, key));
                return it != base->declined.end() && it->second == MemberNotKnown;
            };
            const std::string notKnownText = "Seabass cannot tell which of the files with nearly the same name was in "
                + quoted(path) + " at the last sync";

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
                if (!st.created && st.engineNow == path) {
                    edit.engineTitles = engineTitlesAt(path);
                }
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
                if (!st.created && st.engineNow == path) {
                    edit.engineTitles = engineTitlesAt(path);
                }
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
                if (duplicateKeys.count(key) && !rSet.count(key) && bSet.count(key)) {
                    heldBack.insert(memberItemKey(r.id, key));
                }
                if (!eligible(key) || rSet.count(key)) {
                    continue;
                }
                const std::string itemKeyText = memberItemKey(r.id, key);
                if (bp && bSet.count(key) && removeNotTold(key)) {
                    refuseRowNotTold(r.id, path, key, memberState(key), st.deps, true);
                } else if (bp && bSet.count(key)) {
                    auto edit = removeEdit(key, itemKeyText);
                    finish(edit, true, EngineUpdateReason::RekordboxRemoved,
                           changer() + " took this track out of " + quoted(path) + since(), key);
                    removes.push_back(std::move(edit));
                } else if (bp && !notKnown(key) && !leftOpen(itemKeyText)) {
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
                    const bool unsureFile = notKnown(key);
                    const auto reason =
                        unsureFile ? EngineUpdateReason::RecordedFileUnsure : EngineUpdateReason::NoBaselineEngineMember;
                    auto edit = removeEdit(key, itemKeyText);
                    finish(edit, true, reason,
                           "Take it out of " + engineName + "'s " + quoted(path), key);
                    EngineUpdateConflict conflict;
                    conflict.header = makeHeader(itemKeyText, false, true, reason,
                                                 engineName + "'s " + quoted(path)
                                                     + " holds this track and rekordbox's does not"
                                                     + (unsureFile
                                                            ? ". " + notKnownText
                                                            : std::string("; no earlier record says which side changed it")),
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
                if (!eligible(key) && !eSet.count(key)) {
                    heldBack.insert(memberItemKey(r.id, key));
                }
                if (!eligible(key) || eSet.count(key)) {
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

            // Engine's one row may be another track's (#488): never put in.
            for (const auto &key : rm) {
                if (addSet.count(key) && rowNotTold(key, {r.id})) {
                    addSet.erase(key);
                    refuseRowNotTold(r.id, path, key, memberState(key), st.deps);
                }
            }

            // The order of the members both keep.
            std::set<std::string> common;
            for (const auto &key : rm) {
                if (!eSet.count(key) || duplicateKeys.count(key)) {
                    continue;
                }
                // Not moved where Engine's entry may be another track's, and
                // not recorded as in: it may not be (#488).
                if (rowNotTold(key, {r.id})) {
                    heldBack.insert(memberItemKey(r.id, key));
                    continue;
                }
                common.insert(key);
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
                        if (orderOfBefore) {
                            earlierOrder = hasOrderOfBefore(*orderOfBefore, rm, bp->members);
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
                    } else if (rb == bb && eb != bb && !leftOpen(orderItemKey(r.id))
                               && !declinedNow(orderItemKey(r.id), engineUpdateStateHash(orderStateOf(rm)))) {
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
            // A track of theirs the record cannot place: then nothing says who
            // changed the order, and Engine's stays unless the DJ ticks it.
            const bool orderUnsure = !moved.empty() && std::any_of(rc.begin(), rc.end(), notKnown);
            const std::string orderText = wholeOrder
                ? describeOrderDifference(rm, em, rc, ec, moved, engineName) + (orderUnsure ? ". " + notKnownText : "")
                : std::string();
            // The playlist's order, as rekordbox has it: the order item's
            // state, so a declined order stays out until rekordbox's moves.
            const std::string orderState = orderOfBefore ? reorderedHereState(*orderOfBefore)
                : wholeOrder                             ? orderStateOf(rm)
                                                         : std::string("order:");

            // A copy of the same song Engine's playlist holds in place of
            // one rekordbox's adds, of a file rekordbox does not list at
            // all: it goes out as the other goes in (alignTo's swap). Not
            // while a track entry is left out (#508): rekordbox may list
            // that copy in the entry that did not read.
            std::set<std::string> swapped;
            for (const auto &key : rm) {
                if (!addSet.count(key) || in.rekordboxTracksMissing()) {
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
                    finish(edit, !notKnown(key), EngineUpdateReason::SameSongCopy,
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
                        const bool unsure = notKnown(key);
                        finish(add, !unsure,
                               unsure  ? EngineUpdateReason::RecordedFileUnsure
                               : known ? EngineUpdateReason::RekordboxAdded
                                       : EngineUpdateReason::NoBaselineAddition,
                               unsure ? "rekordbox's " + quoted(path) + " holds this track and " + engineName
                                       + "'s does not. " + notKnownText
                               : known ? changer() + " added this track to " + quoted(path) + since()
                                     : "No earlier record of this playlist: rekordbox's " + quoted(path)
                                         + " holds this track and " + engineName + "'s does not",
                               key);
                        adds.push_back(std::move(add));
                    } else if (!wholeOrder) {
                        auto remove = removeEdit(key, memberItemKey(r.id, key));
                        const std::string text = orderUnsure
                            ? "This track has another place in " + quoted(path) + " in rekordbox. " + notKnownText
                            : changer() + " moved this track within " + quoted(path) + since();
                        finish(remove, !orderUnsure, orderReason, text, key);
                        finish(add, !orderUnsure, orderReason, text, key);
                        removes.push_back(std::move(remove));
                        adds.push_back(std::move(add));
                    } else {
                        // One item, the playlist's order: every move goes
                        // with it, ticked or not.
                        auto remove = removeEdit(key, orderItemKey(r.id));
                        add.header.key = orderItemKey(r.id);
                        // Left open before, Engine's may be the DJ's own by
                        // now: offered, never ticked (#570).
                        const bool ticked = !orderUnsure && !leftOpen(orderItemKey(r.id));
                        for (auto *edit : {&remove, &add}) {
                            auto deps = std::move(edit->header.dependsOn);
                            edit->header = makeHeader(edit->header.key, ticked, false, orderReason, orderText, orderState,
                                                      std::move(deps));
                            edit->bothOrders = engineUpdateStateHash(orderStateOf(rm) + "in Engine " + orderStateOf(em));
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

    // The members, the record's and rekordbox's, and the order under this id.
    std::set<std::string> keysInside(std::uint32_t id) const
    {
        std::set<std::string> keys{orderItemKey(id)};
        for (const BaselinePlaylist *list : {base ? base->findPlaylist(id) : nullptr, now.findPlaylist(id)}) {
            for (const auto &member : list ? list->members : std::vector<std::string>()) {
                keys.insert(memberItemKey(id, member));
            }
        }
        return keys;
    }

    // The record keeps a playlist's members and order under this id.
    void holdPlaylist(std::uint32_t id)
    {
        heldBack.merge(keysInside(id));
    }

    // The record's marks of what was left open (#570) that both libraries
    // agree on by now. In doubt the mark stays: it only asks.
    void settleWhatWasLeftOpen()
    {
        if (!base || in.rekordboxTracksMissing()) {
            return;
        }
        for (auto it = base->declined.lower_bound(leftOpenKey({})); it != base->declined.end(); ++it) {
            const auto itemKeyText = leftOpenItem(it->first);
            if (!itemKeyText) {
                break;
            }
            const auto item = parseItemKey(*itemKeyText);
            if (item && agreed(*item)) {
                out.leftOpenSettled.push_back(*itemKeyText);
            }
        }
    }

    bool agreed(const ItemKey &item) const
    {
        const auto rekordboxRow = rByKey.find(item.pathKey);
        const bool inRekordbox = rekordboxRow != rByKey.end();
        const Track *e = engineRow(item.pathKey);
        if (item.kind == ItemKey::Kind::Track) {
            return inRekordbox == (eByKey.count(item.pathKey) > 0);
        }
        if (item.kind == ItemKey::Kind::Rating || item.kind == ItemKey::Kind::Comment) {
            if (!inRekordbox || !eByKey.count(item.pathKey)) {
                return true;  // no two values left
            }
            const Track &r = *rekordboxRow->second;
            if (!e) {
                return false;
            }
            return item.kind == ItemKey::Kind::Rating ? effectiveRating(r.rating) == effectiveRating(e->rating)
                                                      : !r.commentUnread && r.comment == e->comment;
        }
        const BaselinePlaylist *r = now.findPlaylist(item.playlistId);
        if (!r) {
            return true;
        }
        if (item.kind == ItemKey::Kind::Playlist) {
            return countAt(r->path) > 0;
        }
        // Engine's copy: where the plan found it, or at either name.
        std::set<std::string> paths{r->path};
        if (const auto st = status.find(r->id); st != status.end() && !st->second.engineNow.empty()) {
            paths.insert(st->second.engineNow);
        }
        if (const BaselinePlaylist *b = base->findPlaylist(r->id)) {
            paths.insert(b->path);
        }
        std::vector<const std::vector<std::string> *> lists;
        for (const auto &path : paths) {
            if (const auto list = eMembers.find(path); list != eMembers.end()) {
                lists.push_back(&list->second);
            }
        }
        if (item.kind == ItemKey::Kind::Member) {
            const auto has = [&](const std::vector<std::string> &members) {
                return std::find(members.begin(), members.end(), item.pathKey) != members.end();
            };
            const bool inEngine = std::any_of(lists.begin(), lists.end(), [&](const auto *list) { return has(*list); });
            return has(r->members) == inEngine;
        }
        if (item.kind != ItemKey::Kind::Order || lists.empty()) {
            return false;
        }
        const std::set<std::string> ours(r->members.begin(), r->members.end());
        return std::all_of(lists.begin(), lists.end(), [&](const auto *list) {
            const std::set<std::string> theirs(list->begin(), list->end());
            return keepOnly(firstOccurrences(r->members), theirs) == keepOnly(firstOccurrences(*list), ours);
        });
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
        std::vector<MetadataEdit> unrecordedGenres;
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
                const auto ratingsDiffer = [&] {
                    auto c = conflictOf(EngineUpdateReason::NoBaselineValuesDiffer,
                                        "Ratings differ (rekordbox " + starsText(rv) + ", " + engineName + " "
                                            + starsText(ev) + ") and no earlier record says which side changed");
                    c.rekordboxChoice.emplace_back(
                        toEngine(rv, true, EngineUpdateReason::NoBaselineValuesDiffer, c.rekordboxSide));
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
                        // Seabass wrote the recorded rating and rekordbox now
                        // has another: rekordbox's export writes master.db's
                        // ratings, which never saw Seabass's, so this is as
                        // likely the export bringing back the old one as a
                        // change in rekordbox. It asks, once: answered with
                        // Engine's, the answer is remembered with rekordbox's
                        // rating then, and while an export brings that same
                        // rating back, Engine's goes back by itself.
                        const std::string remembered = keptRatingAnswer(ev, state);
                        const auto answer = base->declined.find(itemKeyText);
                        if (answer != base->declined.end() && answer->second == remembered) {
                            auto restore = toRekordbox(ev, true, EngineUpdateReason::ExportDropped,
                                                       "rekordbox's export brought back " + starsText(rv)
                                                           + " again; " + engineName + "'s " + starsText(ev)
                                                           + " was kept when Sync last asked, so it goes back");
                            restore.restoresSeabassWrite = true;
                            restore.rememberAs = remembered;
                            out.restoresToRekordbox.push_back(std::move(restore));
                        } else {
                            auto c = conflictOf(EngineUpdateReason::OriginUnknown,
                                                "rekordbox has " + starsText(rv) + " where Seabass wrote "
                                                    + starsText(bv) + ", which " + engineName
                                                    + " still has: nothing recorded whether rekordbox changed it "
                                                      "or an export brought back an older one");
                            c.rekordboxChoice.emplace_back(toEngine(rv, true, EngineUpdateReason::OriginUnknown,
                                                                    c.rekordboxSide));
                            c.engineSide = "Keep " + engineName + "'s " + starsText(ev)
                                + " and write the rating back onto rekordbox";
                            auto back = toRekordbox(ev, true, EngineUpdateReason::OriginUnknown,
                                                    "Put " + starsText(ev) + " back on rekordbox");
                            back.restoresSeabassWrite = true;  // the record says Seabass wrote it
                            back.rememberAs = remembered;      // and asks once
                            c.engineChoice.emplace_back(std::move(back));
                            out.conflicts.push_back(std::move(c));
                        }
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
                    } else if (!bv && leftOpen(itemKeyText)) {
                        out.conflicts.push_back(ratingsDiffer());
                    } else {
                        auto c = conflictOf(EngineUpdateReason::BothChanged,
                                            "Both sides changed the rating since they were last the same "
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
                    out.conflicts.push_back(ratingsDiffer());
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
                                                            noRecordOpening() + "rekordbox has a rating ("
                                                                + starsText(rv) + ") and " + engineName
                                                                + " has none"));
                }
            }

            // Comment. Where rekordbox's differs from the recorded one and
            // Engine's does not, rekordbox changed it, unless Seabass wrote
            // the recorded one (#108, seabassCommentMarker): rekordbox's
            // master.db never sees a comment Seabass writes, so the next
            // export may bring back the one rekordbox had before, and
            // nothing says which it was. That asks. A comment rekordbox
            // lacks is never assumed dropped, and one export.pdb could not
            // read (#508) is not compared at all.
            if (r->comment != e->comment && !r->commentUnread) {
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
                const bool seabassWroteIt = [&] {
                    if (!b) {
                        return false;
                    }
                    const auto marker = base->declined.find(itemKeyText);
                    return marker != base->declined.end() && marker->second == seabassCommentMarker(b->comment);
                }();
                if (b && b->comment == e->comment && !r->comment.empty() && !seabassWroteIt) {
                    out.metadataToEngine.push_back(
                        toEngine(true, EngineUpdateReason::RekordboxChanged, "rekordbox changed the comment" + since()));
                } else if (b && b->comment == e->comment && !r->comment.empty()) {
                    // Keeping Engine's writes nothing: Sync does not write
                    // comments onto rekordbox, so the answer says that
                    // rekordbox keeps its own, which the next record then
                    // holds (the question does not come back; Engine's
                    // stays Engine's own).
                    auto c = conflictOf(
                        EngineUpdateReason::OriginUnknown,
                        b->comment.empty()
                            ? "rekordbox has a comment where Seabass cleared it, and " + engineName
                                  + " has none: rekordbox may have a new one, or an export brought back the old one"
                            : "rekordbox's comment is not the one Seabass wrote, which " + engineName
                                  + " still has: rekordbox may have changed it, or an export brought back the old "
                                    "one");
                    c.engineSide = e->comment.empty()
                        ? "Leave " + engineName + " without a comment; rekordbox keeps its own"
                        : "Keep " + engineName + "'s comment " + shortQuoted(e->comment) + "; rekordbox keeps its own";
                    out.conflicts.push_back(std::move(c));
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
                } else if (b && !(b->comment.empty() && leftOpen(itemKeyText))) {
                    out.conflicts.push_back(conflictOf(EngineUpdateReason::BothChanged,
                                                       "Both sides changed the comment since they were last "
                                                       "the same"));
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
                                                            noRecordOpening() + "rekordbox has a comment and "
                                                                + engineName + " has none"));
                }
            }

            planGenre(key, *r, *e, unrecordedGenres);
        }
        askUnrecordedGenres(unrecordedGenres);
    }

    // A value of a track the record does not hold: on a stick with a
    // record that is the track's (one saved without a row, #508), not the
    // stick's.
    std::string noRecordOpening() const
    {
        return base ? "No earlier record of this track: " : "No earlier record of this stick: ";
    }

    std::string foldedGenre(const std::string &genre) const { return in.foldGenre ? in.foldGenre(genre) : genre; }

    MetadataEdit genreToEngine(const std::string &key, const Track &r, const Track &e, bool checked,
                               EngineUpdateReason reason, std::string text) const
    {
        MetadataEdit m;
        m.field = MetadataEdit::Field::Genre;
        m.direction = MetadataEdit::Direction::ToEngine;
        m.rekordbox = r;
        m.engine = e;
        m.pathKey = key;
        m.genre = r.genre;
        m.header = makeHeader(genreItemKey(key), checked, false, reason, std::move(text),
                              "genre:" + foldedGenre(r.genre));
        return m;
    }

    // Genre (#368). Compared folded (case and outer blanks are one genre),
    // written as rekordbox spells it, onto Engine only. The record's genre
    // is the companion's, for the track's exact path. A change is one
    // side's own only where exactly one library differs from the recorded
    // genre and the record vouches for every save since (authorUnknown
    // false: no save cut off, no older Seabass's); anything else asks, and
    // nothing is ticked. A genre nothing recorded joins the one question
    // of askUnrecordedGenres. A genre a library could not read is never
    // ticked: rekordbox's gives nothing to write, Engine's asks.
    void planGenre(const std::string &key, const Track &r, const Track &e, std::vector<MetadataEdit> &unrecorded)
    {
        if (r.genreUnread) {
            return;
        }
        const std::string rf = foldedGenre(r.genre);
        const std::string ef = foldedGenre(e.genre);
        if (!e.genreUnread && rf == ef) {
            return;
        }
        const std::string engineName = catalogDisplayName("engine");
        const auto ask = [&](EngineUpdateReason reason, std::string text) {
            EngineUpdateConflict c;
            c.header = makeHeader(genreItemKey(key), false, true, reason, std::move(text), "genre:" + rf);
            c.pathKey = key;
            c.rekordboxSide = r.genre.empty()
                ? "Clear the genre in " + engineName + " (rekordbox has none)"
                : "Set the genre in " + engineName + " to " + shortQuoted(r.genre) + " (rekordbox's)";
            c.engineSide = e.genre.empty() ? "Leave " + engineName + " without a genre"
                                           : "Keep " + engineName + "'s genre " + shortQuoted(e.genre);
            c.rekordboxChoice.emplace_back(genreToEngine(key, r, e, true, reason, c.rekordboxSide));
            out.conflicts.push_back(std::move(c));
        };
        // Engine's genre unread: the save writes only over the genre the
        // page read (RestoreMetadataChange), so there is nothing to offer.
        if (e.genreUnread) {
            EngineOwnItem kept;
            kept.engine = e;
            kept.header = makeHeader(genreItemKey(key), false, false, EngineUpdateReason::OriginUnknown,
                                     engineName + "'s genre of this track could not be read, and is left as it is",
                                     "genre:" + rf);
            out.engineOwnKept.push_back(std::move(kept));
            return;
        }
        std::optional<std::string> recorded;
        bool seabassWroteIt = false;  // #370: the record's genre is one Seabass wrote
        if (in.genresRecorded) {
            const auto at = in.recordedGenres.find({key, relativeOf(r.filePath)});
            if (at != in.recordedGenres.end()) {
                recorded = foldedGenre(at->second);
                if (base) {
                    const auto marker = base->declined.find(genreItemKey(key));
                    seabassWroteIt =
                        marker != base->declined.end() && marker->second == seabassGenreMarker(at->second);
                }
            }
        }
        // Engine without the genre both libraries had: as likely a new Engine
        // library beside the old record as the DJ clearing it on the player.
        // Never Engine's own change on that alone: the one question.
        if (!recorded || (ef.empty() && !recorded->empty() && *recorded == rf)) {
            if (!recorded && rf.empty()) {
                EngineOwnItem kept;
                kept.engine = e;
                kept.header = makeHeader(genreItemKey(key), false, false, EngineUpdateReason::NoBaselineEngineValue,
                                         engineName
                                             + "'s own genre: rekordbox has none, and with no earlier record nothing "
                                               "is removed",
                                         "genre:" + rf);
                out.engineOwnKept.push_back(std::move(kept));
                return;
            }
            unrecorded.push_back(genreToEngine(key, r, e, true, EngineUpdateReason::NoBaselineValuesDiffer,
                                               "Use rekordbox's genre in " + engineName));
            return;
        }
        const std::string &bf = *recorded;
        if (authorUnknown()) {
            ask(EngineUpdateReason::OriginUnknown,
                "The genres differ, and a save since Seabass last recorded the stick did not finish or was an older "
                "Seabass's: nothing says which side changed it");
        } else if (bf == ef && rf.empty()) {
            ask(EngineUpdateReason::OriginUnknown,
                "rekordbox no longer has the genre " + engineName + " has, and nothing says it was removed there");
        } else if (bf == ef && seabassWroteIt) {
            // #370: Seabass wrote the recorded genre into every library (a
            // Browse edit), so an export that brought rekordbox's old genre
            // back reads exactly like rekordbox changing it: ask, as the
            // comment does (#108). The limit: a Sync by Seabass 1.0 drops
            // the mark (it keeps only the declines of items it offered, and
            // it offers no genre). Any 1.0 save also leaves the record of an
            // unknown author and the companion unbound, so the next Sync
            // here still asks. Once a Sync here has recorded the genre
            // again without the mark, an export that brings the old one
            // back is ticked by the branch below as "rekordbox changed the
            // genre": a row the DJ sees and can untick, never applied
            // silently.
            ask(EngineUpdateReason::OriginUnknown,
                "rekordbox's genre is not the one Seabass wrote, which " + engineName
                    + " still has: rekordbox may have changed it, or an export brought back the old one");
        } else if (bf == ef) {
            out.metadataToEngine.push_back(genreToEngine(key, r, e, true, EngineUpdateReason::RekordboxChanged,
                                                         "rekordbox changed the genre" + since()));
        } else if (bf == rf) {
            EngineOwnItem kept;
            kept.engine = e;
            kept.header = makeHeader(genreItemKey(key), false, false, EngineUpdateReason::EngineOwn,
                                     "The genre changed in the " + std::string(product_names::kEngineDjLibrary)
                                         + " after Seabass last recorded the stick",
                                     "genre:" + rf);
            out.engineOwnKept.push_back(std::move(kept));
        } else {
            ask(EngineUpdateReason::BothChanged,
                "Both sides changed the genre since they were last the same, or the recorded genre is "
                "neither side's");
        }
    }

    // #368: every genre nothing recorded is ONE question, unticked: the first
    // Sync of a stick may hold hundreds. Each track in it carries its own
    // key and both its genres as its state, so Engine's side declines it
    // track by track: a declined track stays out while its two genres stay
    // as they were, and one that changed comes back alone.
    void askUnrecordedGenres(std::vector<MetadataEdit> &unrecorded)
    {
        for (MetadataEdit &m : unrecorded) {
            m.header.rekordboxState =
                "genres:" + foldedGenre(m.rekordbox.genre) + '\x1f' + foldedGenre(m.engine.genre);
        }
        if (base) {
            std::erase_if(unrecorded, [&](const MetadataEdit &m) {
                const auto it = base->declined.find(m.header.key);
                if (it == base->declined.end() || it->second != m.header.rekordboxState) {
                    return false;
                }
                genreSuppressed.insert(m.header.key);
                return true;
            });
        }
        if (unrecorded.empty()) {
            return;
        }
        const std::string engineName = catalogDisplayName("engine");
        std::string state = "genres:";
        for (const MetadataEdit &m : unrecorded) {
            state += m.pathKey + '\x1f' + foldedGenre(m.rekordbox.genre) + '\x1f' + foldedGenre(m.engine.genre)
                + '\x1e';
        }
        const std::size_t n = unrecorded.size();
        const std::string tracks = n == 1 ? "this track" : "these " + std::to_string(n) + " tracks";
        EngineUpdateConflict c;
        c.header = makeHeader(UnrecordedGenresItemKey, false, true, EngineUpdateReason::NoBaselineValuesDiffer,
                              (n == 1 ? std::string("1 track has") : std::to_string(n) + " tracks have")
                                  + " a genre in rekordbox that " + engineName
                                  + " does not have, and Seabass cannot tell which side changed it. Choose one side "
                                    "for all, or leave it open.",
                              state);
        c.rekordboxSide = "Use rekordbox's genre for " + tracks + " in " + engineName;
        c.engineSide = "Keep " + engineName + "'s genres";
        for (MetadataEdit &m : unrecorded) {
            c.rekordboxChoice.emplace_back(std::move(m));
        }
        unrecorded.clear();
        out.conflicts.push_back(std::move(c));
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
            if (unreadAmong({r, e})) {
                continue;  // not "no cues": left alone (#263)
            }
            const BaselineTrack *b = base ? base->findTrack(key) : nullptr;
            // #516 round 5: the same loop on two pads (sameLoopHoldOut).
            // Neither rule can tell which pad is which: held out, with or
            // without a record, in Sync Cue Points' words.
            if (!sameLoopHoldOut(*e, *r, cueToleranceFor(r->bpm, e->bpm).ms).empty()) {
                holdOutTrackCues(key, *r, *e, b, std::nullopt);
                continue;
            }
            // #516: Engine holds a hot cue and a loop on one pad, which
            // rekordbox cannot: Sync reads that loop under the pad it has
            // (or gets) in rekordbox, which the pad-by-pad record does not
            // know, and Sync's rules do not know the record. Such a track
            // is held out here unless Sync Cue Points has nothing to do.
            // Recorded without any cue but one at 0:00, as after a save that
            // left them open (#570), there is none rekordbox deleted: offered
            // as without a record.
            const bool loopBesideHotCue = engineHoldsLoopBesideHotCue(*e);
            const bool cuesRecorded = b && std::any_of(b->cues.begin(), b->cues.end(), [](const BaselineCue &cue) {
                return !isJunkCue(cue.cue);
            });
            if (loopBesideHotCue && cuesRecorded) {
                holdOutLoopBesideHotCue(key, *r, *e, *b);
            } else if (b && !loopBesideHotCue) {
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
            add(cueItemKey(key, padCue(pad)), cuePadState(pad, cues));
        }
        for (const CuePoint &cue : byPosition(memory)) {
            add(cueItemKey(key, cue), cueMemoryState(&cue));
        }
        for (const CuePoint &cue : eMain) {
            const bool rekordboxHas = std::any_of(memory.begin(), memory.end(), [&](const CuePoint &own) {
                return sameCuePlace(own, cue, toleranceMs);
            });
            if (!rekordboxHas) {
                add(cueItemKey(key, cue), cueMemoryState(nullptr));
            }
        }
        return items;
    }

    // A track with a record whose Engine pad holds a hot cue and a loop
    // (#516). Sync Cue Points only says whether there is anything to do:
    // its rules know no record, so its plan would undo what rekordbox
    // deleted (a pad, a memory cue Engine holds on a pad). Nothing to do:
    // no row. Otherwise one row, never ticked, holds the track's cues out
    // and says where to sync them; every cue item of the track, the
    // record's own among them, keeps its recorded value.
    void holdOutLoopBesideHotCue(const std::string &key, const Track &r, const Track &e, const BaselineTrack &b)
    {
        std::vector<int> pads;
        for (int pad = 1; pad <= FreePadCount; ++pad) {
            const auto onPad = [&](bool isLoop) {
                return std::any_of(e.cues.begin(), e.cues.end(), [&](const CuePoint &cue) {
                    return isHotCue(cue) && cue.hotCueNumber == pad && cue.isLoop == isLoop;
                });
            };
            if (onPad(false) && onPad(true)) {
                pads.push_back(pad);
            }
        }
        std::string padText;
        for (std::size_t i = 0; i < pads.size(); ++i) {
            padText += (i == 0 ? "" : i + 1 == pads.size() ? " and " : ", ") + std::to_string(pads[i]);
        }
        const std::string engineName = catalogDisplayName("engine");
        holdOutTrackCues(key, r, e, &b,
                         engineName + " has a hot cue and a loop on pad" + (pads.size() == 1 ? " " : "s ") + padText
                             + ". rekordbox keeps them on two pads, so this page cannot tell what changed, and "
                               "the cue points are not synced here. "
                             + syncCuePointsAdvice(engineName));
    }

    // One row, never ticked, that holds a track's cues out, if Sync Cue
    // Points has anything to do for it (or `evenIfQuiet`): `text`, or what
    // Sync Cue Points says where it holds the track out itself. Every cue item of the
    // track, the record's own (`b`) among them, keeps its recorded value.
    void holdOutTrackCues(const std::string &key, const Track &r, const Track &e, const BaselineTrack *b,
                          std::optional<std::string> text, bool evenIfQuiet = false)
    {
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, {}, {});
        if (!evenIfQuiet && !plan.needsChoice && plan.direction == SyncPlan::Direction::None) {
            return;
        }
        if (!text) {
            text = plan.reasonText;
        }
        std::vector<CueItemState> items = fallbackItems(key, r, e, plan.positionToleranceMs);
        for (const BaselineCue &cue : b ? b->cues : std::vector<BaselineCue>{}) {
            const std::string itemKeyText = cueItemKey(key, cue.cue);
            const bool listed = std::any_of(items.begin(), items.end(),
                                            [&](const CueItemState &item) { return item.key == itemKeyText; });
            if (!listed) {
                const std::string state =
                    isHotCue(cue.cue) ? cuePadState(cue.cue.hotCueNumber, {}) : cueMemoryState(nullptr);  // rekordbox has none
                items.push_back(CueItemState{itemKeyText, engineUpdateStateHash(state)});
            }
        }
        if (items.empty()) {
            return;
        }
        EngineOwnItem kept;
        kept.engine = e;
        kept.header = cueHeader(items, false, false, EngineUpdateReason::LoopBesideHotCueHeldOut, std::move(*text));
        out.engineOwnKept.push_back(std::move(kept));
    }

    // No record of the track's cues: exactly what Sync Cue Points decides for the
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
        const std::string opening = base && base->findTrack(key) ? "No cue points of this track are on record: "
                                                                 : noRecordOpening();
        // Where an Engine loop beside a hot cue goes in rekordbox (#516):
        // Sync Cue Points shows it beside the row, this page in the row.
        // Only where rekordbox is written: a row onto Engine moves nothing.
        const auto withPadNote = [&plan](std::string text) {
            if (plan.padNote.empty() || plan.direction == SyncPlan::Direction::ToB) {
                return text;
            }
            const char last = text.empty() ? '.' : text.back();
            return text + (last == '.' || last == '?' ? " " : ". ") + plan.padNote;
        };
        // #516's last check took an answer away, or both: this page's two
        // ways out are always both, so the track is held out, and said.
        if (plan.needsChoice && (!plan.offersA || !plan.offersB)) {
            EngineOwnItem kept;
            kept.engine = e;
            kept.header = cueHeader(
                items, false, false, EngineUpdateReason::LoopBesideHotCueHeldOut,
                plan.reason == SyncPlan::Reason::LoopsHeldOut ? plan.reasonText : withheldHere(plan, r, e));
            out.engineOwnKept.push_back(std::move(kept));
            return;
        }
        if (plan.needsChoice) {
            EngineUpdateConflict conflict;
            conflict.header =
                cueHeader(items, false, true, EngineUpdateReason::NoBaselineCues, withPadNote(plan.reasonText));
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
            CueEdit edit{
                cueHeader(items, true, false,
                          plan.reason == SyncPlan::Reason::StartCueOverEngine ? EngineUpdateReason::StartCueOverEngine
                                                                              : EngineUpdateReason::EngineOverEmptyPad,
                          withPadNote(plan.reasonText)),
                plan, key};
            edit.startCueOverEngine = plan.reason == SyncPlan::Reason::StartCueOverEngine;
            out.cuesToRekordbox.push_back(std::move(edit));
            return;
        }
        CueEdit edit{cueHeader(items, true, false, EngineUpdateReason::NoBaselineCues,
                               ontoEngine ? opening + "rekordbox's cues go to " + engineName
                                       + ", as Sync Cue Points decides"
                                          : withPadNote(opening + engineName
                                                        + "'s cues go to rekordbox, as Sync Cue Points decides")),
                     plan, key};
        (ontoEngine ? out.cuesToEngine : out.cuesToRekordbox).push_back(std::move(edit));
    }

    // The three-way merge (planTrackCuesMerged), its writes held to the
    // last check of Sync Cue Points (#516 round 5, review 4's M2): a track
    // Sync Cue Points held out was recorded at a save and then written
    // here, the loop onto two pads. As there, only where Engine holds a
    // loop; a write that fails holds the whole track out. Rule 5 is not
    // for these writes (round 6, review 5's M1): the merge carries only
    // part of each side on purpose (one row a direction, a pad in
    // conflict apart, Engine's own changes and what the DJ declined left
    // alone), and the record decides what goes over, said in its rows.
    void planTrackCues(const std::string &key, const Track &r, const Track &e, const BaselineTrack &b)
    {
        const std::size_t kept = out.engineOwnKept.size();
        const std::size_t toEngine = out.cuesToEngine.size();
        const std::size_t toRekordbox = out.cuesToRekordbox.size();
        const std::size_t conflicts = out.conflicts.size();
        planTrackCuesMerged(key, r, e, b);
        const std::vector<CuePoint> real = withoutJunkCues(e.cues);
        if (std::none_of(real.begin(), real.end(), [](const CuePoint &c) { return isHotCue(c) && c.isLoop; })) {
            return;
        }
        const double tol = cueToleranceFor(r.bpm, e.bpm).ms;
        // The first finding, in the DJ's words (round 4 of the review, N1).
        std::string firstSaid;
        const auto fails = [&](const CueEdit &edit, const std::string &said) {
            const bool ontoEngine = edit.plan.direction == SyncPlan::Direction::ToB;
            const std::string problem = lastCheckProblem(ontoEngine ? r : e, ontoEngine ? e : r, edit.plan.cuesToApply,
                                                         said, edit.plan.cuesLeftOut, false, tol, tol, false);
            if (!problem.empty() && firstSaid.empty()) {
                firstSaid = lastCheckSays(problem, ontoEngine ? r : e, ontoEngine ? e : r);
            }
            return !problem.empty();
        };
        bool failed = false;
        for (const auto *rows : {&out.cuesToEngine, &out.cuesToRekordbox}) {
            const std::size_t from = rows == &out.cuesToEngine ? toEngine : toRekordbox;
            for (std::size_t i = from; i < rows->size(); ++i) {
                failed = failed || fails((*rows)[i], (*rows)[i].header.reasonText + " " + (*rows)[i].plan.reasonText);
            }
        }
        // A conflict's answer is written over its direction's row, which
        // it depends on: what that row says, the answer's write does too.
        const auto rowsSay = [&](bool ontoEngine) {
            std::string text;
            const auto &rows = ontoEngine ? out.cuesToEngine : out.cuesToRekordbox;
            for (std::size_t i = ontoEngine ? toEngine : toRekordbox; i < rows.size(); ++i) {
                text += " " + rows[i].header.reasonText + " " + rows[i].plan.reasonText;
            }
            return text;
        };
        for (std::size_t i = conflicts; i < out.conflicts.size(); ++i) {
            for (const auto *choice : {&out.conflicts[i].rekordboxChoice, &out.conflicts[i].engineChoice}) {
                for (const EngineUpdateEdit &edit : *choice) {
                    if (const auto *cueEdit = std::get_if<CueEdit>(&edit)) {
                        const bool ontoEngine = cueEdit->plan.direction == SyncPlan::Direction::ToB;
                        failed = failed
                            || fails(*cueEdit, out.conflicts[i].header.reasonText + " " + cueEdit->plan.reasonText
                                                   + rowsSay(ontoEngine));
                    }
                }
            }
        }
        if (!failed) {
            return;
        }
        out.engineOwnKept.resize(kept);
        out.cuesToEngine.resize(toEngine);
        out.cuesToRekordbox.resize(toRekordbox);
        out.conflicts.resize(conflicts);
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, {}, {});
        holdOutTrackCues(key, r, e, &b,
                         plan.reason == SyncPlan::Reason::LoopsHeldOut
                             ? plan.reasonText
                             : "This page leaves the cue points of this track alone: syncing them, " + firstSaid,
                         true);
    }

    // A track whose answer Sync Cue Points withholds (`plan`, rekordbox as
    // A): this page offers both ways or none, so it says what the way not
    // offered would do, how to have it, and that Sync Cue Points offers
    // the other (round 4 of the review, S3).
    static std::string withheldHere(const SyncPlan &plan, const Track &r, const Track &e)
    {
        const std::string first = plan.lastCheck.substr(0, plan.lastCheck.find("; "));
        const bool rekordboxWithheld = !plan.offersA;
        const Track &source = rekordboxWithheld ? r : e;
        const Track &target = rekordboxWithheld ? e : r;
        const std::string opening = "The cue points of this track differ and are not synced here: "
            + catalogDisplayName(source.format) + "'s cues cannot be used, as " + lastCheckSays(first, source, target);
        // Both answers withheld, only Keep both left (review 5, second
        // NIT): neither side's cues are offered, so the text says why for
        // the other one too and does not say Sync Cue Points offers it.
        if (!plan.offersA && !plan.offersB) {
            const std::size_t at = plan.lastCheck.find("; ");
            const std::string second = at == std::string::npos ? std::string() : plan.lastCheck.substr(at + 2);
            const std::string next = second.substr(0, second.find("; "));
            return opening
                + (next.empty() ? ""
                                : " " + catalogDisplayName(target.format) + "'s cannot either, as "
                                      + lastCheckSays(next, target, source))
                + " Sync Cue Points offers only to keep both.";
        }
        return opening + " Sync Cue Points offers " + catalogDisplayName(target.format) + "'s.";
    }

    // The three-way merge of one track's cues. Each pad is an item, each
    // memory cue or loop another, named by the baseline's place. Engine is
    // read in rekordbox's terms (cuesFromEngine against rekordbox's cues
    // and the baseline's memory cues): a pad at a memory cue's place is
    // that memory cue. What rekordbox changed is applied onto Engine's
    // set, which is translated back (translateCuesForEngine against
    // Engine's cues, so nothing shuffles pads) and written only when it
    // differs from what Engine has.
    void planTrackCuesMerged(const std::string &key, const Track &r, const Track &e, const BaselineTrack &b)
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
        const std::vector<CuePoint> leftOut = translateCuesForEngine(rC, eC, tol, e.engineCueWriteShiftMs, startPads).leftOut;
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
        // The names typed in Engine that go with the places of its cues, for
        // the row (#549): `en` has them, `rn` comes instead. Each cue looks
        // at its own kind, the pad's loop or its cue. A name the record has
        // as rekordbox's own is rekordbox's to change.
        const auto namesGoing = [&](const std::vector<CuePoint> &en, const std::vector<CuePoint> &rn,
                                    const std::vector<const BaselineCue *> &recorded) {
            std::string text;
            for (const CuePoint &cue : en) {
                const std::string name = withoutTrailingNuls(cue.comment);
                if (!isTypedCueName(cue) || within(rn, cue) > 0
                    || std::any_of(recorded.begin(), recorded.end(), [&](const BaselineCue *row) {
                           return row->origin == ValueOrigin::Rekordbox && row->cue.isLoop == cue.isLoop
                               && withoutTrailingNuls(row->cue.comment) == name;
                       })) {
                    continue;
                }
                const std::string its = "its name in " + engineName + ", " + shortQuoted(name);
                const auto instead = std::find_if(rn.begin(), rn.end(),
                                                  [&](const CuePoint &other) { return other.isLoop == cue.isLoop; });
                if (rn.empty()) {
                    text += ", and " + its + ", goes too";
                } else if (instead == rn.end() || !isTypedCueName(*instead)) {
                    text += ", without " + its;
                } else if (withoutTrailingNuls(instead->comment) != name) {
                    text += ", and " + its + ", becomes " + shortQuoted(withoutTrailingNuls(instead->comment));
                }
            }
            return text;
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
        // #560: a cue rekordbox had before Seabass wrote over it, that
        // rekordbox's export brought back (replacedCues). Engine's goes back
        // over it onto rekordbox, ticked: rekordbox's cue on the pad, or
        // the memory cue, goes from every write onto rekordbox, so a pad
        // never holds two. A question about a cue Seabass wrote, answered
        // Engine's way, writes Engine's over rekordbox's the same way.
        std::vector<Pending> broughtBack;
        std::set<int> dropPads;
        std::vector<CuePoint> dropMemory;
        std::vector<CuePoint> padsBack;  // Engine's cues on dropPads
        std::set<int> askedPads;
        std::vector<CuePoint> askedPadsBack;
        std::vector<CuePoint> askedMemory;  // rekordbox's memory cues near one Seabass removed
        // Brought back means rekordbox's cues where the mark says, within a
        // millisecond: an export puts back what it had to the sample. A cue
        // only near it is asked about (#560 review round 3).
        const auto sameWritten = [](const std::vector<CuePoint> &x, const std::vector<CuePoint> &y) {
            return sameCuesForSync(x, y, 1.0);
        };
        // What Seabass did to a pad rekordbox had `before` on.
        const auto seabassDid = [&](const std::vector<CuePoint> &now, const std::vector<CuePoint> &before) {
            if (now.empty()) {
                return std::string("cleared it");
            }
            if (now.size() == 1 && before.size() == 1 && now[0].isLoop && !before[0].isLoop
                && std::abs(now[0].positionMs - before[0].positionMs) <= 1.0) {
                return "made it a loop at " + places(before);
            }
            return "moved it to " + places(now);
        };
        const auto replacedAt = [&](const std::string &cueKey) {
            return base ? replacedCues(*base, cueKey) : std::nullopt;
        };
        const std::vector<CuePoint> memoryReplaced =
            base ? replacedMemoryCues(*base, key) : std::vector<CuePoint>{};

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
                // Both hold what the mark says rekordbox had: it is spent.
                const std::string padKey = cueItemKey(key, padCue(pad));
                if (const auto was = replacedAt(padKey); was && sameWritten(*was, rn)) {
                    out.cueMarksSettled.push_back(padKey);
                }
                continue;
            }
            const std::string itemKeyText = cueItemKey(key, padCue(pad));
            const std::string state = cuePadState(pad, rn);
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
                const auto replaced = rn.empty() ? std::nullopt : replacedAt(itemKeyText);
                if (replaced && sameWritten(*replaced, rn)) {
                    dropPads.insert(pad);
                    padsBack.insert(padsBack.end(), en.begin(), en.end());
                    broughtBack.push_back(Pending{item, EngineUpdateReason::ExportBroughtBack,
                                                  "rekordbox's export brought back " + padName + " at " + places(rn)
                                                      + "; Seabass had " + seabassDid(en, rn)});
                    continue;
                }
                if (!rn.empty() && (replaced || originOf(bnRows) == ValueOrigin::Seabass)) {
                    // Seabass wrote this pad. rekordbox's cue there now is
                    // a change made in rekordbox, or an older one its
                    // export brought back: nothing on the stick says which.
                    std::string what = replaced
                        ? "rekordbox has " + padName + " at " + places(rn) + "; Seabass had "
                            + (seabassDid(en, *replaced).starts_with("moved")
                                   ? seabassDid(en, *replaced) + " from " + places(*replaced)
                                   : seabassDid(en, *replaced))
                        : "rekordbox has " + padName + " at " + places(rn) + ", where Seabass had written "
                            + places(bn) + ", and nothing recorded what rekordbox had there before";
                    // The names typed in Engine that rekordbox's way takes
                    // (#549), said as the choice's.
                    if (std::string going = namesGoing(en, rn, bnRows); !going.empty()) {
                        if (going.starts_with(", and ")) {
                            going.replace(0, std::string_view(", and ").size(), ", ");
                        }
                        what += "; if you pick rekordbox's" + going;
                    }
                    conflicting.push_back(Pending{item,
                                                  replaced ? EngineUpdateReason::BothChanged
                                                           : EngineUpdateReason::OriginUnknown,
                                                  what,
                                                  "Set " + padName + " in " + engineName + " to " + places(rn)
                                                      + ", rekordbox's position",
                                                  en.empty() ? "Leave " + padName + " in " + engineName
                                                          + " empty and clear it in rekordbox"
                                                             : "Keep " + padName + " in " + engineName + " at "
                                                          + places(en) + " and write it onto rekordbox"});
                    rekordboxWay.push_back([pad, rn](Target t) { (*t.first)[pad] = rn; });
                    askedPads.insert(pad);
                    askedPadsBack.insert(askedPadsBack.end(), en.begin(), en.end());
                    continue;
                }
                if (!rn.empty()) {
                    tHot[pad] = rn;
                    toEngine.push_back(bn.empty() ? Pending{item, EngineUpdateReason::RekordboxAdded,
                                                            "rekordbox set " + padName + " (" + places(rn) + ")"}
                                                  : Pending{item, EngineUpdateReason::RekordboxChanged,
                                                            "rekordbox set " + padName + " to " + places(rn)
                                                                + " (was " + places(bn) + ")" + namesGoing(en, rn, bnRows)});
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
                                               "rekordbox cleared " + padName + " (" + places(bn) + ")"
                                                   + namesGoing(en, {}, bnRows)});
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
                                              + "; both sides changed it since they were last the same "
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
                keptAsEngineOwn(itemKeyText, cueMemoryState(&rc), engineName + " took out " + memoryName(bc));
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
            const CueItemState item{itemKeyText, engineUpdateStateHash(cueMemoryState(nullptr))};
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
                std::vector<CuePoint> engines;
                // The pads it is on in Engine, with Engine's names.
                std::copy_if(eHotCues.begin(), eHotCues.end(), std::back_inserter(engines), [&](const CuePoint &cue) {
                    return sameCuePlace(cue, bc, tol) && within(seen.hotCues, cue) == 0;
                });
                removeMemory(tMem, bc);
                toEngine.push_back(
                    Pending{item, EngineUpdateReason::RekordboxRemoved,
                            "rekordbox removed " + memoryName(bc) + namesGoing(engines, {}, {row})});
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
        // A memory cue Seabass removed that both hold again: its mark is spent.
        for (const CuePoint &gone : memoryReplaced) {
            const bool inRekordbox = std::any_of(rMem.begin(), rMem.end(),
                                                 [&](const CuePoint &rc) { return sameCuePlace(rc, gone, 1.0); });
            // Engine holds it on a pad; its cue point nearby, or no pad
            // free for it, is not holding it.
            if (inRekordbox && within(seen.memoryCues, gone) > 0) {
                out.cueMarksSettled.push_back(cueItemKey(key, gone));
            }
        }
        for (std::size_t i = 0; i < rMem.size(); ++i) {
            const CuePoint &rc = rMem[i];
            if (rUsed[i] || within(seen.memoryCues, rc) > 0) {
                continue;  // level
            }
            // One Seabass removed (#560) is brought back whatever Engine has
            // near it: Engine's cue point or full pads do not hold it.
            const bool marked = std::any_of(memoryReplaced.begin(), memoryReplaced.end(),
                                            [&](const CuePoint &cue) { return sameCuePlace(cue, rc, 1.0); });
            if (!marked && (within(eMain, rc) > 0 || within(leftOut, rc) > 0)) {
                continue;  // no pad is free for it on Engine
            }
            const CueItemState item{cueItemKey(key, rc), engineUpdateStateHash(cueMemoryState(&rc))};
            if (declinedAt(item)) {
                cueSuppressed.insert(item.key);
                continue;
            }
            if (marked) {
                dropMemory.push_back(rc);
                broughtBack.push_back(Pending{item, EngineUpdateReason::ExportBroughtBack,
                                              "rekordbox's export brought back " + memoryName(rc)
                                                  + "; Seabass had removed it"});
                continue;
            }
            if (const auto removedNear = std::find_if(memoryReplaced.begin(), memoryReplaced.end(),
                                               [&](const CuePoint &cue) { return sameCuePlace(cue, rc, tol); });
                removedNear != memoryReplaced.end()) {
                // Near the one Seabass removed, not on it: rekordbox's new
                // cue, or the old one moved there; nothing says which.
                conflicting.push_back(Pending{item, EngineUpdateReason::BothChanged,
                                              "rekordbox has " + memoryName(rc) + "; Seabass had removed the one at "
                                                  + places({*removedNear}),
                                              "Add " + memoryName(rc) + " to " + engineName + ", rekordbox's",
                                              "Leave " + memoryName(rc) + " out of " + engineName
                                                  + " and remove it from rekordbox"});
                rekordboxWay.push_back([rc](Target t) { t.second->push_back(rc); });
                askedMemory.push_back(rc);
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
        // rekordbox's cue that `cue` is on Engine, and which of its name and
        // colour Engine takes: what rekordbox changed since the last record,
        // unless Engine has one of the DJ's own by now, which stays. What
        // Seabass wrote says nothing about rekordbox: an export that never
        // saw it differs from the record without anybody changing it there.
        // Its hot cue on that pad, or a memory cue at the place: Engine has
        // those on pads.
        const auto changedInRekordbox = [&](const CuePoint &cue) -> std::pair<const CuePoint *, LabelsBrought> {
            const auto is = [&](const CuePoint &other, bool hot) {
                return isHotCue(other) == hot && (!hot || (isHotCue(cue) && other.hotCueNumber == cue.hotCueNumber))
                    && sameCuePlace(other, cue, tol);
            };
            for (const bool hot : {true, false}) {
                const auto now = std::find_if(r.cues.begin(), r.cues.end(), [&](const CuePoint &c) { return is(c, hot); });
                if (now == r.cues.end()) {
                    continue;
                }
                const auto then =
                    std::find_if(b.cues.begin(), b.cues.end(), [&](const BaselineCue &c) { return is(c.cue, hot); });
                if (then == b.cues.end() || then->origin == ValueOrigin::Seabass) {
                    return {&*now, LabelsBrought{}};
                }
                const auto had = std::find_if(e.cues.begin(), e.cues.end(), [&](const CuePoint &c) {
                    return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && sameCuePlace(c, cue, tol);
                });
                const auto color = [](const CuePoint &c) { return c.color == "#000000" ? std::string() : c.color; };
                const std::string nameThen = withoutTrailingNuls(then->cue.comment);
                const bool ownName = had != e.cues.end() && isTypedCueName(*had) && withoutTrailingNuls(had->comment) != nameThen;
                const bool ownColor = had != e.cues.end() && !color(*had).empty() && color(*had) != color(then->cue)
                    && !(isHotCue(*had) && isEngineDefaultPadColourHex(had->hotCueNumber, had->color));
                return {&*now, LabelsBrought{!ownName && isTypedCueName(*now) && withoutTrailingNuls(now->comment) != nameThen,
                                             !ownColor && !color(*now).empty() && color(*now) != color(then->cue)}};
            }
            return {nullptr, LabelsBrought{}};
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
            const EngineCueTranslation translation = translateCuesForEngine(cues, eC, tol, e.engineCueWriteShiftMs, startPads);
            const auto withStartCues = [&](const std::vector<CuePoint> &list) {
                return withStartCuesOf(e.cues, eC, list, true, nullptr, e.engineCueWriteShiftMs);
            };
            if (sameCuesForSync(withStartCues(translation.cues), withStartCues(eC), tol)) {
                return std::nullopt;
            }
            std::vector<CuePoint> written = withStartCues(keepExistingColours(translation.cues, eC, tol));
            // Engine's names and colours stay, but where only rekordbox
            // changed its own since the last record (#549).
            for (CuePoint &cue : written) {
                const auto [now, brings] = changedInRekordbox(cue);
                if (brings.name) {
                    cue.comment = now->comment;
                }
                if (brings.color) {
                    cue.color = now->color;
                    cue.paletteCode = now->paletteCode;
                }
            }
            written = keepNamesAndColours(std::move(written), e.cues, tol, true, false,
                                          [&](const CuePoint &cue) { return changedInRekordbox(cue).second; });
            SyncPlan plan = cuePlan(r, e, SyncPlan::Direction::ToB, std::move(written), tol);
            plan.cuesLeftOut = translation.leftOut;
            return plan;
        };
        // The names in Engine that a write onto it replaces on cues that stay
        // where they are, though nobody recorded whose they were: said.
        const auto unknownNamesReplaced = [&](const SyncPlan &plan) {
            std::string text;
            for (const CuePoint &cue : plan.cuesToApply) {
                const auto had = std::find_if(e.cues.begin(), e.cues.end(), [&](const CuePoint &c) {
                    return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && sameCuePlace(c, cue, tol);
                });
                if (had == e.cues.end() || !isTypedCueName(*had)
                    || withoutTrailingNuls(had->comment) == withoutTrailingNuls(cue.comment)
                    || std::none_of(b.cues.begin(), b.cues.end(), [&](const BaselineCue &row) {
                           return row.origin == ValueOrigin::Unknown && row.cue.isLoop == cue.isLoop
                               && std::abs(row.cue.positionMs - cue.positionMs) <= tol;
                       })) {
                    continue;
                }
                text += "; " + (isHotCue(cue) ? "pad " + std::to_string(cue.hotCueNumber) : std::string("the cue point"))
                    + "'s name in " + engineName + ", " + shortQuoted(withoutTrailingNuls(had->comment)) + ", becomes "
                    + shortQuoted(withoutTrailingNuls(cue.comment));
            }
            return text;
        };
        // rekordbox's cues with Engine's over the 0:00 ones and `extra`
        // added: every write onto rekordbox carries Engine's cues back over
        // the start cues, a conflict's choice too, as it is the last write.
        // The cues brought back go (dropPads, dropMemory), Engine's on
        // those pads in their place.
        // Engine's way of several cues, as it is: how many go onto
        // rekordbox, and the memory cues it takes from rekordbox.
        const auto engineWayText = [&](std::size_t all, std::size_t onto, const std::vector<CuePoint> &takenOut) {
            std::vector<std::string> does;
            if (onto > 0) {
                does.push_back(onto >= all ? std::string("write them onto rekordbox")
                                           : "write " + std::to_string(onto) + " of them onto rekordbox");
            }
            if (takenOut.size() == 1) {
                does.push_back("remove " + memoryName(takenOut.front()) + " from rekordbox");
            } else if (takenOut.size() > 1) {
                does.push_back("remove " + std::to_string(takenOut.size()) + " memory cues from rekordbox");
            }
            std::string text = "Keep these " + std::to_string(all) + " cues in " + engineName;
            if (does.size() == 1) {
                text += " and " + does[0];
            } else if (does.size() == 2) {
                text += ", " + does[0] + " and " + does[1];
            }
            return text;
        };
        const auto ontoRekordbox = [&](const std::vector<CuePoint> &extra) {
            std::vector<CuePoint> cues =
                withEngineCuesOverEmptyPads(withEngineCuesOverStartCues(r.cues, goingBack), emptyGoingBack);
            std::erase_if(cues, [&](const CuePoint &cue) {
                if (isHotCue(cue)) {
                    return dropPads.count(cue.hotCueNumber) > 0;
                }
                return std::any_of(dropMemory.begin(), dropMemory.end(),
                                   [&](const CuePoint &gone) { return sameCuePlace(gone, cue, 1.0); });
            });
            cues.insert(cues.end(), padsBack.begin(), padsBack.end());
            cues.insert(cues.end(), extra.begin(), extra.end());
            return cuePlan(r, e, SyncPlan::Direction::ToA, keepColoursOverEngineOwn(std::move(cues), r.cues), tol);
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
                const std::string renamed = unknownNamesReplaced(*plan);
                text += renamed;
                // Every item in full, for the last check (planTrackCues):
                // the row says the first three and how many more.
                for (const Pending &p : toEngine) {
                    plan->reasonText += (plan->reasonText.empty() ? "" : "; ") + p.text;
                }
                plan->reasonText += renamed;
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
        if (!restored.empty() || !overStart.empty() || !overEmpty.empty() || !broughtBack.empty()) {
            std::string text;
            if (!restored.empty()) {
                const std::size_t n = restoreCues.size();
                text = "rekordbox's export dropped " + std::to_string(n)
                    + (n == 1 ? " cue Seabass had synced from " + engineName + "; it goes back"
                              : " cues Seabass had synced from " + engineName + "; they go back");
            }
            for (const Pending &back : broughtBack) {
                text += (text.empty() ? "" : "; ") + back.text;
            }
            if (!overStart.empty()) {
                text += (text.empty() ? "" : "; ") + describeStartCuesOverEngine(goingBack);
            }
            if (!overEmpty.empty()) {
                text += (text.empty() ? "" : "; ") + describeEngineCuesOverEmptyPads(emptyGoingBack);
            }
            std::vector<Pending> items = restored;
            items.insert(items.end(), broughtBack.begin(), broughtBack.end());
            items.insert(items.end(), overStart.begin(), overStart.end());
            items.insert(items.end(), overEmpty.begin(), overEmpty.end());
            const EngineUpdateReason reason = !restored.empty() ? EngineUpdateReason::ExportDropped
                : !broughtBack.empty()                          ? EngineUpdateReason::ExportBroughtBack
                : !overStart.empty()                            ? EngineUpdateReason::StartCueOverEngine
                                                                : EngineUpdateReason::EngineOverEmptyPad;
            CueEdit edit{cueHeader(itemsOf(items), true, false, reason, std::move(text)), ontoRekordbox(restoreCues),
                         key};
            // Whatever the reason says (a restore carries ExportDropped),
            // this write puts Engine's cue over the 0:00 one when there is one.
            edit.startCueOverEngine = !overStart.empty();
            if (restored.empty()) {
                // The plan says it as SyncPlanner's would.
                edit.plan.reason = !broughtBack.empty() ? edit.plan.reason
                    : overStart.empty()                 ? SyncPlan::Reason::EngineOverEmptyPad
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
                conflict.engineSide = !askedPads.empty() || !askedMemory.empty()
                    ? engineWayText(conflicting.size(), askedPads.size() + unknownCues.size(), askedMemory)
                    : unknownCues.empty()
                    ? "Keep these " + n + " cues in " + engineName + " as they are"
                    : "Keep these " + n + " cues in " + engineName + " and write the ones rekordbox lacks back "
                      "onto rekordbox";
            }
            std::string allConflicting;  // in full, for the last check (planTrackCues)
            for (const Pending &p : conflicting) {
                allConflicting += (allConflicting.empty() ? "" : "; ") + p.text;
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
                const std::string renamed = unknownNamesReplaced(*plan);
                plan->reasonText = allConflicting + renamed;
                if (!renamed.empty()) {
                    conflict.header.reasonText += "; if you pick rekordbox's" + ("," + renamed.substr(1));
                }
                conflict.rekordboxChoice.emplace_back(CueEdit{
                    cueHeader(itemsOf(conflicting), true, false, conflicting.front().reason, conflict.rekordboxSide),
                    std::move(*plan), key});
            }
            if (!unknownCues.empty() || !askedPads.empty() || !askedMemory.empty()) {
                // Engine's way of the pads asked about writes Engine's over
                // rekordbox's there too: the last write onto rekordbox.
                dropPads.insert(askedPads.begin(), askedPads.end());
                dropMemory.insert(dropMemory.end(), askedMemory.begin(), askedMemory.end());
                padsBack.insert(padsBack.end(), askedPadsBack.begin(), askedPadsBack.end());
                std::vector<CuePoint> back = restoreCues;
                back.insert(back.end(), unknownCues.begin(), unknownCues.end());
                SyncPlan plan = ontoRekordbox(back);
                plan.reasonText = allConflicting;
                conflict.engineChoice.emplace_back(CueEdit{
                    cueHeader(itemsOf(conflicting), true, false, conflicting.front().reason, conflict.engineSide),
                    std::move(plan), key});
            }
            out.conflicts.push_back(std::move(conflict));
        }
    }

    // What the DJ declined for this track or for another of nearly its name,
    // the record cannot say which (rekeyed): offered again, without a tick,
    // while rekordbox's state of it is the one declined.
    void untickDeclinedForEither()
    {
        if (!base || base->declined.empty()) {
            return;
        }
        const auto maybeDeclined = [&](const std::string &key, const std::string &state) {
            const auto it = base->declined.find(key);
            return it != base->declined.end() && it->second == declinedForEither(state) && !declinedForTheOldItem(key);
        };
        eachDecidable(out, [&](auto &rows) {
            for (auto &row : rows) {
                const auto &items = row.header.cueItems;
                if ((row.header.checkedByDefault || row.header.untickedWithTrack)
                    && (items.empty() ? maybeDeclined(row.header.key, row.header.rekordboxState)
                                      : std::any_of(items.begin(), items.end(), [&](const CueItemState &item) {
                                            return maybeDeclined(item.key, item.rekordboxState);
                                        }))) {
                    row.header.checkedByDefault = false;
                    row.header.untickedWithTrack = false;
                    row.header.reasonText += ". You left this out at an earlier sync, for this track or for another "
                                             "with nearly the same file name";
                }
            }
        });
    }

    // A deleted track that rekordbox exported again is offered unticked:
    // so is its place in a playlist, or the save would bring it along, and
    // a playlist with only such tracks in it, or it would be made empty.
    // The same for one that may be deleted, but that is still to be synced
    // (EngineUpdateItemHeader::forDeletedTrack), and for a new track whose
    // names could not be read (#506).
    void untickWhatNeedsADeletedTrack()
    {
        std::set<std::string> unticked;
        std::set<std::string> deleted;
        for (auto &add : out.tracksToAdd) {
            const bool isDeleted = add.header.reason == EngineUpdateReason::DeletedBefore;
            if (isDeleted || add.header.reason == EngineUpdateReason::DeletionsUnread || add.rekordbox.namesUnread
                || add.rekordbox.artworkUnread) {
                unticked.insert(add.header.key);
            }
            if (isDeleted) {
                deleted.insert(add.header.key);
                add.header.forDeletedTrack = true;
            }
        }
        for (bool grew = !unticked.empty(); grew;) {
            grew = false;
            // Per playlist to create: what is in it.
            struct Inside
            {
                bool any = false;
                bool anyTicked = false;
                bool anyNotDeleted = false;
            };
            std::map<std::string, Inside> inside;
            for (const auto &create : out.playlistsToCreate) {
                inside[create.header.key];
            }
            eachDecidable(out, [&](auto &rows) {
                for (auto &row : rows) {
                    EngineUpdateItemHeader &header = row.header;
                    const auto needsOneOf = [&header](const std::set<std::string> &keys) {
                        return keys.count(header.key) != 0  // rows of one key are one item
                            || std::any_of(header.dependsOn.begin(), header.dependsOn.end(),
                                           [&keys](const std::string &dep) { return keys.count(dep) != 0; });
                    };
                    if (needsOneOf(unticked)) {
                        header.untickedWithTrack = header.untickedWithTrack || header.checkedByDefault;
                        header.checkedByDefault = false;
                        grew = unticked.insert(header.key).second || grew;
                    }
                    if (needsOneOf(deleted)) {
                        header.forDeletedTrack = true;
                        grew = deleted.insert(header.key).second || grew;
                    }
                    // One that Seabass refuses puts nothing in either.
                    if (header.reason == EngineUpdateReason::FilesNotTold) {
                        continue;
                    }
                    for (const std::string &dep : header.dependsOn) {
                        if (const auto playlist = inside.find(dep); playlist != inside.end() && dep != header.key) {
                            Inside &holds = playlist->second;
                            holds.any = true;
                            holds.anyTicked = holds.anyTicked || unticked.count(header.key) == 0;
                            holds.anyNotDeleted = holds.anyNotDeleted || !header.forDeletedTrack;
                        }
                    }
                }
            });
            for (const auto &[key, holds] : inside) {
                if (holds.any && !holds.anyTicked) {
                    grew = unticked.insert(key).second || grew;
                }
                if (holds.any && !holds.anyNotDeleted) {
                    grew = deleted.insert(key).second || grew;
                }
            }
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
        const auto declined = [&](const std::string &key, const std::string &state) { return declinedNow(key, state); };
        std::set<std::string> suppressed;
        std::set<std::string> keptOut = cueSuppressed;
        eachDecidable(out, [&](auto &rows) {
            for (const auto &row : rows) {
                constexpr bool Question = std::is_same_v<std::decay_t<decltype(row)>, EngineUpdateConflict>;
                const auto &items = row.header.cueItems;
                if (items.empty() ? declined(row.header.key, row.header.rekordboxState)
                                  : std::all_of(items.begin(), items.end(), [&](const CueItemState &item) {
                                        return declined(item.key, item.rekordboxState);
                                    })) {
                    suppressed.insert(row.header.key);
                    if constexpr (!Question) {  // a question's is its answer
                        if (items.empty()) {
                            keptOut.insert(row.header.key);
                        }
                        for (const auto &item : items) {
                            keptOut.insert(item.key);
                        }
                    }
                }
            }
        });
        out.keptOut.assign(keptOut.begin(), keptOut.end());
        const auto record = [&](std::set<std::string> keys) {
            keys.insert(cueSuppressed.begin(), cueSuppressed.end());
            keys.insert(genreSuppressed.begin(), genreSuppressed.end());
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
        PlacesLeftOut leftOut;
        for (const MembershipEdit &edit : out.membership) {
            if (edit.kind == MembershipEdit::Kind::Remove || !suppressed.count(edit.header.key)) {
                leftOut.keep(edit);
            } else {
                leftOut.leaveOut(edit);
            }
        }
        for (MembershipEdit &edit : out.membership) {
            if (edit.kind == MembershipEdit::Kind::Add && !suppressed.count(edit.header.key)) {
                edit.afterPathKey = leftOut.placeAfter(edit);
            }
        }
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

void PlacesLeftOut::leaveOut(const MembershipEdit &add)
{
    m_after.emplace(Member{add.playlistPath, add.pathKey}, add.afterPathKey);
}

void PlacesLeftOut::keep(const MembershipEdit &edit)
{
    m_kept.insert({edit.playlistPath, edit.pathKey});
}

std::string PlacesLeftOut::placeAfter(const MembershipEdit &add) const
{
    std::string after = add.afterPathKey;
    // As many steps as there are places: two that name each other end too.
    for (std::size_t steps = 0; steps < m_after.size() && !after.empty(); ++steps) {
        const Member member{add.playlistPath, after};
        const auto at = m_after.find(member);
        if (at == m_after.end() || m_kept.count(member)) {
            break;
        }
        after = at->second;
    }
    return after;
}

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
        && restoresToRekordbox.empty() && cuesToRekordbox.empty() && tags.empty() && conflicts.empty();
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
        && restoresToRekordbox.empty() && tags.empty();
}

namespace
{

// The record's child `childId` inside its folder `folderId`, folded into
// the folder: its members the folder's, the folder a playlist, and the
// declines of the child's members and order the folder's. A record that
// has no such child (made after the fold, or never with it) is left as
// it is.
// A node's own title, by its parentId: its path is its parent's path, a
// separator and the title, so the title is what follows the parent's
// path; at the top level, the whole path. Never cut at a "/": a title may
// hold one (#327). Empty when the parent is not among `nodes`.
template<typename Node>
std::string titleBelowParent(const std::vector<Node> &nodes, const Node &node)
{
    if (node.parentId == 0) {
        return node.path;
    }
    for (const auto &parent : nodes) {
        if (parent.id == node.parentId && node.path.size() > parent.path.size()
            && node.path.compare(0, parent.path.size(), parent.path) == 0) {
            return node.path.substr(parent.path.size() + 1);
        }
    }
    return {};
}

// A node's own name: the reader's title when it gave one, else the one
// its parent's path leaves.
std::string nodeLeaf(const std::vector<PlaylistInfo> &nodes, const PlaylistInfo &node)
{
    return !node.name.empty() ? node.name : !node.titles.empty() ? node.titles.back() : titleBelowParent(nodes, node);
}

// Whether a child of this name has the one Seabass gave it for the folder's
// name `folderName`, or for the name Engine's playlist had when paired.
bool hasSeabassChildName(const std::string &name, const std::string &folderName, const PlaylistTracksChild &pair)
{
    if (name == playlistTracksChildName(folderName)) {
        return true;
    }
    const std::string suffix = playlistTracksChildName({});
    return name.size() > suffix.size() && name.ends_with(suffix)
        && pairedUnderName(pair.enginePath, name.substr(0, name.size() - suffix.size()));
}

// Whether the record knows the child as a playlist of its own (#445, an
// older Seabass synced it so): under another name than Seabass gives a
// folder's tracks, by the folder's name there or Engine's playlist's.
bool recordedAsItsOwn(const RekordboxBaseline &baseline, const PlaylistTracksChild &pair, std::uint32_t folderId,
                      std::uint32_t childId)
{
    const auto &lists = baseline.playlists;
    const BaselinePlaylist *child = baseline.findPlaylist(childId);
    if (!child || child->folder) {
        return false;
    }
    const std::string name = titleBelowParent(lists, *child);
    if (name.empty()) {
        return false;
    }
    const BaselinePlaylist *folder = baseline.findPlaylist(folderId);
    return !hasSeabassChildName(name, folder ? titleBelowParent(lists, *folder) : std::string(), pair);
}

void foldRecordedChild(RekordboxBaseline &baseline, const PlaylistTracksChild &pair, std::uint32_t folderId,
                       std::uint32_t childId)
{
    auto &lists = baseline.playlists;
    const auto child = std::find_if(lists.begin(), lists.end(), [&](const BaselinePlaylist &p) {
        return p.id == childId && p.parentId == folderId && !p.folder;
    });
    const auto folder = std::find_if(lists.begin(), lists.end(), [&](const BaselinePlaylist &p) {
        return p.id == folderId && p.folder;
    });
    if (child == lists.end() || folder == lists.end()
        || !tracksChildFits(pair, folder->path, titleBelowParent(lists, *folder), titleBelowParent(lists, *child))) {
        return;  // not recorded, or the record's ids are another folder's
    }
    folder->members = child->members;
    folder->folder = false;
    lists.erase(child);
    std::map<std::string, std::string> declined;
    for (auto &[key, state] : baseline.declined) {
        auto item = parseItemKey(key);
        if (item && item->playlistId == childId
            && (item->kind == ItemKey::Kind::Member || item->kind == ItemKey::Kind::Order)) {
            item->playlistId = folderId;
            declined[itemKey(*item)] = state;
        } else if (!(item && item->kind == ItemKey::Kind::Playlist && item->playlistId == childId)) {
            declined.emplace(key, state);
        }
    }
    baseline.declined = std::move(declined);
}

}  // namespace

std::vector<PlaylistTracksChild> foldTracksChildren(std::vector<Track> &rekordbox,
                                                    std::vector<PlaylistInfo> &playlists,
                                                    RekordboxBaseline *baseline,
                                                    const std::vector<PlaylistTracksChild> &pairs,
                                                    std::vector<RenamedTracksPlaylist> *renamed)
{
    std::vector<PlaylistTracksChild> gone;
    for (const auto &pair : pairs) {
        const std::uint32_t folderId = pdbIdOf(pair.folderId);
        const std::uint32_t childId = pdbIdOf(pair.childId);
        if (pair.format != "rekordbox" || folderId == 0 || childId == 0 || folderId == childId) {
            continue;
        }
        const auto folder = std::find_if(playlists.begin(), playlists.end(),
                                         [&](const PlaylistInfo &p) { return p.id == folderId; });
        auto child = std::find_if(playlists.begin(), playlists.end(), [&](const PlaylistInfo &p) {
            return p.id == childId && p.parentId == folderId && !p.folder;
        });
        const bool renamedNow = folder != playlists.end() && child != playlists.end()
            && nodeLeaf(playlists, *child) != playlistTracksChildName(nodeLeaf(playlists, *folder));
        const bool ownPlaylist = renamedNow && baseline && recordedAsItsOwn(*baseline, pair, folderId, childId);
        if (baseline && !ownPlaylist) {
            foldRecordedChild(*baseline, pair, folderId, childId);
        }
        if (folder == playlists.end() || !folder->folder) {
            continue;  // stale: the folder is gone, or its id is a playlist's now
        }
        // The record has the folder as Engine's playlist, wherever that was:
        // the pairing's own path does not follow a rename (#455, #456). Ids
        // rekordbox gave to another folder and its playlist are told by the
        // tracks (the planner's unsureFolder).
        const BaselinePlaylist *recordedList = baseline ? baseline->findPlaylist(folderId) : nullptr;
        const bool folderRecorded = recordedList && !recordedList->folder;
        if (ownPlaylist) {
            if (!folderRecorded) {
                continue;  // two playlists there, and two here
            }
            child = playlists.end();  // the folder's own tracks have no playlist left
        }
        const bool fits = child != playlists.end()
            && (folderRecorded || tracksChildFits(pair, folder->path, nodeLeaf(playlists, *folder), nodeLeaf(playlists, *child)));
        if (renamed && renamedNow && child != playlists.end()) {
            const bool nameKept = folderRecorded
                && hasSeabassChildName(nodeLeaf(playlists, *child), titleBelowParent(baseline->playlists, *recordedList), pair);
            renamed->push_back({pair, folder->path, nodeLeaf(playlists, *folder), child->path,
                                nodeLeaf(playlists, *child), fits, folderRecorded, nameKept});
        }
        if (child != playlists.end() && !fits) {
            continue;  // stale: the ids are another folder's now (reused, or numbered anew)
        }
        if (child == playlists.end()) {
            // Gone only while the folder is still Engine's playlist: at its
            // path, or recorded there (renamed in rekordbox since). Else
            // the folder id is another folder's now, and the pair stale.
            bool ours = folder->path == pair.enginePath || folderRecorded;
            if (baseline && !ours) {
                for (const auto &recorded : baseline->playlists) {
                    ours = ours || (recorded.id == folderId && recorded.path == pair.enginePath);
                }
            }
            if (!ours) {
                continue;
            }
            gone.push_back(pair);
            // An empty playlist where the record has one, not a folder:
            // a folder there would read as Engine's playlist made a
            // folder, which takes its playlists with it.
            if (baseline) {
                for (const auto &recorded : baseline->playlists) {
                    if (recorded.id == folderId && !recorded.folder) {
                        folder->folder = false;
                    }
                }
            }
            continue;
        }
        const std::string childPath = child->path;
        const std::vector<std::string> childTitles = child->titles;
        // By the titles where both are known: another playlist can have the
        // child's path (#324).
        const auto isChild = [&](const PlaylistMembership &membership) {
            if (membership.playlistId != 0) {
                return membership.playlistId == childId;
            }
            return membership.titles.empty() || childTitles.empty() ? membership.name == childPath  // path-ok: no titles known
                                                                    : membership.titles == childTitles;
        };
        const std::string folderPath = folder->path;
        const std::vector<std::string> folderTitles = folder->titles;
        for (auto &track : rekordbox) {
            for (auto &membership : track.playlists) {
                if (isChild(membership)) {
                    membership.name = folderPath;
                    membership.playlistId = folderId;
                    membership.titles = folderTitles;
                }
            }
        }
        folder->folder = false;
        playlists.erase(child);
    }
    return gone;
}

std::set<std::string> askedWithoutRecord(const EngineUpdateProposal &proposal)
{
    std::set<std::string> keys;
    for (const auto &conflict : proposal.conflicts) {
        switch (conflict.header.reason) {
        case EngineUpdateReason::NoBaselineImportedRow:
        case EngineUpdateReason::NoBaselineEngineMember:
        case EngineUpdateReason::NoBaselineRenameGuess:
        case EngineUpdateReason::NoBaselineValuesDiffer:
            // Not a genre (#368), nor a cue: those come back by themselves.
            if (const auto item = parseItemKey(conflict.header.key); item && item->kind != ItemKey::Kind::HotCue
                && item->kind != ItemKey::Kind::MemoryCue && item->kind != ItemKey::Kind::MemoryLoop) {
                keys.insert(conflict.header.key);
            }
            keys.insert(conflict.askedAfter.begin(), conflict.askedAfter.end());
            break;
        default:
            break;
        }
    }
    for (const auto &edit : proposal.membership) {
        if (edit.header.reason == EngineUpdateReason::NoBaselineOrder) {
            keys.insert(edit.header.key);
        }
    }
    return keys;
}

int keptOutCount(const std::vector<std::string> &keys)
{
    std::set<std::string> rows;
    for (const auto &key : keys) {
        const auto item = parseItemKey(key);
        const bool cue = item
            && (item->kind == ItemKey::Kind::HotCue || item->kind == ItemKey::Kind::MemoryCue
                || item->kind == ItemKey::Kind::MemoryLoop);
        rows.insert(cue ? "cues of " + item->pathKey : key);
    }
    return static_cast<int>(rows.size());
}

RekordboxBaseline offeringAgain(RekordboxBaseline record, const std::vector<std::string> &keys)
{
    for (const auto &key : keys) {
        record.declined.erase(key);
        if (const auto item = parseItemKey(key); item && item->kind == ItemKey::Kind::Order) {
            markLeftOpen(record, key);
        }
    }
    return record;
}

EngineUpdateProposal EngineUpdatePlanner::plan(const EngineUpdateInput &input)
{
    EngineUpdateProposal proposal = Planner(input).run();
    if (input.tags) {
        planEngineTags(*input.tags, proposal, input.baseline ? input.baseline->declined : std::map<std::string, std::string>{},
                       input.rekordboxTracksMissing());
    }
    return proposal;
}

std::string cueGridMoveItemKey(const std::string &pathKey)
{
    return "analysis:cuemove:" + pathKey;
}

std::string analysisItemKey(AnalysisEdit::Part part, const std::string &pathKey)
{
    return std::string(part == AnalysisEdit::Part::Grid ? "analysis:grid:" : "analysis:waveform:") + pathKey;
}

bool isGenreItemKey(const std::string &key)
{
    return key.rfind("genre:", 0) == 0 || key == UnrecordedGenresItemKey;
}

std::string pathAfterRenames(std::string path, const std::vector<RenameStep> &renames,
                             const std::vector<std::uint32_t> &movedBy)
{
    for (const auto &rename : renames) {
        if (std::find(movedBy.begin(), movedBy.end(), rename.pdbId) == movedBy.end()) {
            continue;
        }
        const std::string &from = rename.fromPath;
        const std::string &to = rename.toPath;
        if (path == from) {
            path = to;
        } else if (path.size() > from.size() && path.compare(0, from.size(), from) == 0 && path[from.size()] == '/') {  // path-ok: only renames of the playlist or a folder above it by id (movedBy) get here
            path = to + path.substr(from.size());
        }
    }
    return path;
}

std::string cuePadState(int pad, const std::vector<CuePoint> &cues)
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

std::string cueMemoryState(const CuePoint *cue)
{
    return cue ? std::string("cue:") + (cue->isLoop ? "loop:" : "memory:") + spellCue(*cue) : "cue:memory:none";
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

std::string keptRatingAnswer(std::optional<int> engineStars, const std::string &rekordboxState)
{
    return "kept " + (engineStars ? std::to_string(*engineStars) : std::string("none")) + " over " + rekordboxState;
}

}  // namespace seabass::domain
