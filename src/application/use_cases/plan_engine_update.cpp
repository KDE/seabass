// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/plan_engine_update.hpp"
#include "domain/product_names.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include "application/genre_spelling.hpp"
#include "application/path_key.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "domain/matching_policy.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

std::string stickRelativePathOf(const std::string &filePath, const std::string &stickRoot)
{
    if (filePath.empty() || stickRoot.empty()) {
        return {};
    }
    // One lexical rule for every catalog (#187): the root's names by key,
    // the long-path prefix taken off, the file's own letters below it.
    const std::optional<std::string> below = infrastructure::paths::spellingBelowStickRoot(stickRoot, filePath);
    return below ? below->substr(1) : std::string();
}

std::function<bool(const std::string &)> fileExistsUnder(const std::string &stickRoot)
{
    return [root = pathFromUtf8(stickRoot)](const std::string &stickRelativePath) {
        if (stickRelativePath.empty()) {
            return false;
        }
        std::error_code ec;
        return std::filesystem::is_regular_file(root / pathFromUtf8(stickRelativePath), ec);
    };
}

void foldEngineUpdateTracksChildren(std::vector<domain::Track> &rekordbox, EngineUpdateStickFacts &facts)
{
    if (facts.tracksChildrenFolded) {
        return;
    }
    facts.tracksChildrenGone =
        domain::foldTracksChildren(rekordbox, facts.rekordboxPlaylists, facts.baseline ? &*facts.baseline : nullptr,
                                   facts.tracksChildren, &facts.tracksChildrenRenamed);
    facts.tracksChildrenFolded = true;
}

void settleEngineUpdateTrackKeys(const std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                                 EngineUpdateStickFacts &facts, const domain::RekordboxBaseline *alsoRecorded)
{
    if (facts.trackKeys) {
        return;
    }
    std::vector<std::string> library;
    library.reserve(rekordbox.size() + engine.size());
    for (const auto *rows : {&rekordbox, &engine}) {
        for (const auto &track : *rows) {
            if (track.streamingSource.empty()) {
                library.push_back(stickRelativePathOf(track.filePath, facts.stickRoot));
            }
        }
    }
    std::vector<std::string> recorded;
    const domain::RekordboxBaseline *own = facts.baseline ? &*facts.baseline : nullptr;
    for (const domain::RekordboxBaseline *record : {own, alsoRecorded}) {
        if (record) {
            for (const auto &track : record->tracks) {
                recorded.push_back(track.stickRelativePath);
            }
        }
    }
    facts.trackKeys = std::make_shared<const StickTrackKeys>(facts.stickRoot, library, recorded);
    if (facts.baseline) {
        facts.baseline = domain::rekeyed(std::move(*facts.baseline), trackKeyFunction(facts.trackKeys));
    }
    // The companion's genres under the same keys as the record's tracks
    // (#368, #474): each is one exact path's, so it goes with that file,
    // under its own key where it has one, also from an older companion that
    // has the plain key. Two genres that land on one track count for none.
    if (!facts.recordedGenres.empty()) {
        const auto keyOf = trackKeyFunction(facts.trackKeys);
        std::map<std::pair<std::string, std::string>, std::string> genres;
        std::set<std::pair<std::string, std::string>> twice;
        for (auto &[track, genre] : facts.recordedGenres) {
            std::pair<std::string, std::string> keyed{keyOf(track.second), track.second};
            if (keyed.first.empty() || twice.count(keyed) != 0) {
                continue;
            }
            if (!genres.emplace(keyed, genre).second) {
                genres.erase(keyed);
                twice.insert(std::move(keyed));
            }
        }
        facts.recordedGenres = std::move(genres);
    }
}

void settleEngineUpdateTwinRows(std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                                EngineUpdateStickFacts &facts)
{
    if (facts.twinRowsSettled || !facts.trackKeys) {
        return;
    }
    facts.twinRowsSettled = true;
    const StickTrackKeys &keys = *facts.trackKeys;
    const auto relative = [&facts](const domain::Track &track) { return stickRelativePathOf(track.filePath, facts.stickRoot); };
    std::vector<std::vector<std::string>> libraries(2);
    std::map<std::string, std::vector<std::size_t>> rekordboxOfKey;  // indexes into `rekordbox`
    for (std::size_t i = 0; i < rekordbox.size(); ++i) {
        if (rekordbox[i].streamingSource.empty()) {
            libraries[0].push_back(relative(rekordbox[i]));
            rekordboxOfKey[keys.keyOf(libraries[0].back())].push_back(i);
        }
    }
    std::map<std::string, std::vector<std::string>> engineOfKey;
    for (const auto &track : engine) {
        if (track.streamingSource.empty()) {
            libraries[1].push_back(relative(track));
            engineOfKey[keys.keyOf(libraries[1].back())].push_back(libraries[1].back());
        }
    }
    // The keys whose rekordbox and Engine rows write an accent otherwise:
    // two tracks, or one stored two ways. Only for them does OneLibrary
    // tell anything (S4), and unread they are not told (S2).
    std::set<std::string> writtenOtherwise;
    for (const auto &[key, paths] : engineOfKey) {
        const auto rows = rekordboxOfKey.find(key);
        if (key.empty() || rows == rekordboxOfKey.end()) {
            continue;
        }
        for (const std::size_t i : rows->second) {
            const std::string path = relative(rekordbox[i]);
            if (std::any_of(paths.begin(), paths.end(),
                            [&](const std::string &e) { return domain::accentsWrittenOtherwise(path, e); })) {
                writtenOtherwise.insert(key);
                break;
            }
        }
    }
    auto &oneLibrary = libraries.emplace_back();
    for (const auto &file : facts.oneLibraryFiles) {
        oneLibrary.push_back(stickRelativePathOf(file, facts.stickRoot));
    }
    if (!writtenOtherwise.empty() && facts.readOneLibraryFiles) {
        try {
            for (const auto &file : facts.readOneLibraryFiles()) {
                oneLibrary.push_back(stickRelativePathOf(file, facts.stickRoot));
            }
        } catch (const std::exception &) {
            facts.oneLibraryNotRead = true;
        }
    }
    facts.twoTracksKeys = keysOfTwoTracks(facts.stickRoot, libraries, keys);
    if (facts.oneLibraryNotRead) {
        for (const auto &key : writtenOtherwise) {
            if (facts.twoTracksKeys.insert(key).second) {
                facts.oneLibraryUnreadKeys.insert(key);
            }
        }
    }
    for (const auto &key : facts.twoTracksKeys) {
        const auto rows = rekordboxOfKey.find(key);
        if (rows == rekordboxOfKey.end()) {
            continue;
        }
        std::vector<std::string> paths;
        for (const std::size_t i : rows->second) {
            paths.push_back(relative(rekordbox[i]));
        }
        std::optional<std::size_t> first;
        const auto spelled = engineOfKey.find(key);
        if (spelled != engineOfKey.end()) {
            if (spelled->second.size() != 1) {
                continue;
            }
            first = domain::spelledAs(paths, spelled->second.front());
            if (!first) {
                facts.notToldKeys.insert(key);
            }
        } else if (facts.fileExists) {
            // Engine gets the row of the file that is there (#488 M1).
            std::vector<std::size_t> there;
            for (std::size_t j = 0; j < paths.size(); ++j) {
                if (facts.fileExists(paths[j])) {
                    there.push_back(j);
                }
            }
            if (there.size() == 1) {
                first = there.front();
            }
        }
        if (first && *first != 0) {
            // In the place of the first of its key: no other row moves.
            std::swap(rekordbox[rows->second.front()], rekordbox[rows->second[*first]]);
        }
    }
}

namespace
{

// "2026-12-25" as "25 December", with the year when it is not this one;
// empty for anything else.
std::string dayText(const std::string &date)
{
    static constexpr std::array<const char *, 12> Months{"January", "February", "March",     "April",   "May",      "June",
                                                         "July",    "August",   "September", "October", "November", "December"};
    int year = 0;
    int month = 0;
    int day = 0;
    char rest = 0;
    if (std::sscanf(date.c_str(), "%4d-%2d-%2d%c", &year, &month, &day, &rest) != 3 || month < 1 || month > 12 || day < 1
        || day > 31) {
        return {};
    }
    // The year here, as the date is the day here.
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const std::string text = std::to_string(day) + " " + Months[static_cast<std::size_t>(month - 1)];
    return year == local.tm_year + 1900 ? text : text + " " + std::to_string(year);
}

}  // namespace

namespace
{

std::atomic<std::uint64_t> deletedKeysComputed{0};

std::string deletedKeyOf(const std::string &stickRelativePath)
{
    ++deletedKeysComputed;
    return normalizedPathKey(stickRelativePath);
}

}  // namespace

DeletedTracks::DeletedTracks(std::vector<domain::DeletedTrack> tracks)
    : m_tracks(std::move(tracks))
{
    for (const domain::DeletedTrack &track : m_tracks) {
        m_byPath.emplace(deletedKeyOf(track.stickRelativePath), &track);
        if (!track.artist.empty() && !track.title.empty() && track.lengthSeconds > 0.0) {
            m_byName.emplace(std::pair{track.artist, track.title}, &track);
        }
    }
}

std::uint64_t DeletedTracks::keysComputedForTesting()
{
    return deletedKeysComputed.load();
}

std::optional<domain::DeletedBefore> DeletedTracks::find(const domain::Track &rekordbox, const std::string &stickRelativePath) const
{
    std::optional<domain::DeletedBefore> found;
    if (m_tracks.empty() || stickRelativePath.empty()) {
        return found;
    }
    const auto lengthFits = [&rekordbox](const domain::DeletedTrack &track) {
        return track.lengthSeconds > 0.0 && rekordbox.durationSeconds > 0.0
            && std::abs(track.lengthSeconds - rekordbox.durationSeconds) <= domain::MatchingPolicy::exactMatchSeconds();
    };
    const auto [first, last] = m_byPath.equal_range(deletedKeyOf(stickRelativePath));
    for (auto at = first; at != last; ++at) {
        const domain::DeletedTrack &track = *at->second;
        const bool bothLengths = track.lengthSeconds > 0.0 && rekordbox.durationSeconds > 0.0;
        const auto differs = [](const std::string &a, const std::string &b) { return !a.empty() && !b.empty() && a != b; };
        if (bothLengths && !lengthFits(track) && differs(track.artist, rekordbox.artist) && differs(track.title, rekordbox.title)) {
            continue;
        }
        const bool sure = lengthFits(track) && track.artist == rekordbox.artist && track.title == rekordbox.title
            && !domain::accentsWrittenOtherwise(track.stickRelativePath, stickRelativePath);
        if (!found || (sure && !found->sure)) {
            found = domain::DeletedBefore{dayText(track.date), sure, false};
        }
    }
    if (found) {
        return found;
    }
    // At another path: rekordbox names the folder after tags that may have
    // changed since. It may as well be another copy, so never sure.
    const auto [named, namedLast] = m_byName.equal_range({rekordbox.artist, rekordbox.title});
    for (auto at = named; at != namedLast; ++at) {
        if (lengthFits(*at->second)) {
            return domain::DeletedBefore{dayText(at->second->date), false, true};
        }
    }
    return found;
}

domain::EngineUpdateInput buildEngineUpdateInput(std::vector<domain::Track> rekordbox,
                                                 std::vector<domain::Track> engine, EngineUpdateStickFacts facts)
{
    foldEngineUpdateTracksChildren(rekordbox, facts);
    settleEngineUpdateTrackKeys(rekordbox, engine, facts);
    domain::EngineUpdateInput in;
    for (const auto &pair : facts.tracksChildren) {
        // Folded: the folder reads as a playlist, its child is not there.
        const auto nodeAt = [&facts](std::int64_t id) {
            return std::find_if(facts.rekordboxPlaylists.begin(), facts.rekordboxPlaylists.end(),
                                [id](const domain::PlaylistInfo &p) { return static_cast<std::int64_t>(p.id) == id; });
        };
        const auto folder = nodeAt(pair.folderId);
        if (folder != facts.rekordboxPlaylists.end() && !folder->folder
            && nodeAt(pair.childId) == facts.rekordboxPlaylists.end()
            && std::find(facts.tracksChildrenGone.begin(), facts.tracksChildrenGone.end(), pair)
                   == facts.tracksChildrenGone.end()) {
            in.tracksChildren.push_back(pair);
        }
    }
    settleEngineUpdateTwinRows(rekordbox, engine, facts);
    in.twoTracksKeys = facts.twoTracksKeys;
    in.oneLibraryUnreadKeys = facts.oneLibraryUnreadKeys;
    in.tracksChildrenGone = std::move(facts.tracksChildrenGone);
    in.tracksChildrenRenamed = std::move(facts.tracksChildrenRenamed);
    if (!facts.deletedTracks.empty()) {
        const DeletedTracks deleted(std::move(facts.deletedTracks));
        for (const auto &track : rekordbox) {
            const std::string relative = stickRelativePathOf(track.filePath, facts.stickRoot);
            if (const auto before = deleted.find(track, relative)) {
                in.deletedBefore.emplace(relative, *before);
            }
        }
    }
    in.deletionNotes = facts.deletionNotes;
    in.rekordbox = std::move(rekordbox);
    in.engine = std::move(engine);
    in.rekordboxPlaylists = std::move(facts.rekordboxPlaylists);
    in.enginePlaylists = std::move(facts.enginePlaylists);
    in.baseline = std::move(facts.baseline);
    in.currentSequence = facts.currentSequence;
    in.enginePdbImportKey = std::move(facts.enginePdbImportKey);
    in.stickRelativeOf = [root = std::move(facts.stickRoot)](const std::string &filePath) {
        return stickRelativePathOf(filePath, root);
    };
    in.unsureKeys = facts.trackKeys->unsure();
    in.recordUnsureKeys = facts.trackKeys->recordUnsure();
    in.recordedApartKeys = facts.trackKeys->recordedApart();
    in.pathKeyOf = trackKeyFunction(std::move(facts.trackKeys));
    in.fileExists = std::move(facts.fileExists);
    in.stickFiles = &SyncLibraries::stickFiles();
    in.genresRecorded = facts.genresRecorded;
    in.recordedGenres = std::move(facts.recordedGenres);
    in.foldGenre = [](std::string_view genre) { return foldedGenre(genre); };
    return in;
}

std::vector<std::pair<const domain::Track *, const domain::Track *>>
engineUpdatePairs(const std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine,
                  const EngineUpdateStickFacts &facts)
{
    std::vector<domain::Track> rows;
    std::vector<const domain::Track *> original;
    for (const auto &track : engine) {
        if (track.streamingSource.empty()) {
            rows.push_back(track);
            original.push_back(&track);
        }
    }
    std::vector<std::pair<const domain::Track *, const domain::Track *>> pairs;
    for (const auto &[r, e] :
         domain::matchTracks(rekordbox, rows, domain::MatchScope::OneStick, &SyncLibraries::stickFiles())) {
        if (facts.trackKeys
            && facts.trackKeys->twoFiles(stickRelativePathOf(r->filePath, facts.stickRoot),
                                         stickRelativePathOf(e->filePath, facts.stickRoot))) {
            continue;
        }
        pairs.emplace_back(r, original[static_cast<std::size_t>(e - rows.data())]);
    }
    return pairs;
}


namespace
{

std::string deletionsUnreadText(const domain::EngineUpdateProposal &proposal)
{
    if (proposal.tracksToAdd.empty() || proposal.deletionNotes == domain::DeletionNotes::Known) {
        return {};
    }
    return proposal.deletionNotes == domain::DeletionNotes::NewerSeabass
        ? " A newer Seabass noted which tracks you deleted on this stick, and this one cannot read that, so no new track is "
          "selected. Update Seabass, or look through the new tracks before you save."
        : " Seabass could not read which tracks you deleted on this stick, so no new track is selected. Tick the ones you want, "
          "then save. Those you leave out stay unticked from then on.";
}

}  // namespace

std::string engineUpdateIntroText(const domain::EngineUpdateProposal &proposal)
{
    if (proposal.hasBaseline) {
        return "Compared with how this stick looked when Seabass last saved it, export "
               + std::to_string(proposal.baselineSequence) + "."
               + (proposal.authorUnknown && !proposal.empty()
                      ? " An older Seabass may have saved to this stick since without recording it. Where Seabass "
                        "cannot tell who changed something, it asks."
                      : "")
               + deletionsUnreadText(proposal);
    }
    // #368: a genre left undecided is asked again (no record says whose it
    // is), unlike the rest.
    const bool genresAsked = std::any_of(proposal.conflicts.begin(), proposal.conflicts.end(), [](const auto &c) {
        return c.header.key == domain::UnrecordedGenresItemKey || domain::isGenreItemKey(c.header.key);
    });
    const std::string unread = deletionsUnreadText(proposal);
    return "No earlier record of this stick. What rekordbox has and " + std::string(domain::product_names::kEngineDj)
           + " lacks is taken as added in rekordbox" + (unread.empty() ? " and is selected" : "") + "; what "
           + std::string(domain::product_names::kEngineDj) + " has and rekordbox lacks is left for you to decide. Anything you leave "
           "undecided counts as " + std::string(domain::product_names::kEngineDj) + "'s own from now on and is not asked again"
           + (genresAsked ? ", except genres, which are asked again." : ".") + unread;
}

}  // namespace seabass::application
