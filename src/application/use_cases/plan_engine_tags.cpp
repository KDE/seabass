// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/plan_engine_tags.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <system_error>
#include <utility>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/my_tags.hpp"

namespace seabass::application
{

namespace
{

std::int64_t numberOf(const std::string &id)
{
    std::int64_t number = 0;
    const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), number);
    return error == std::errc() && end == id.data() + id.size() ? number : 0;
}

std::shared_ptr<const domain::MyTagVocabulary> vocabularyOf(const std::vector<domain::Track> &tracks)
{
    for (const domain::Track &track : tracks) {
        if (track.myTags.vocabulary) {
            return track.myTags.vocabulary;
        }
    }
    return nullptr;
}

}  // namespace

std::shared_ptr<const domain::TagPlanInput> engineTagInput(const std::vector<domain::Track> &rekordbox,
                                                           const std::vector<domain::Track> &engine,
                                                           const EngineUpdateStickFacts &facts)
{
    const EngineTagFacts &tags = facts.tags;
    // exportExt.pdb read, and no track has a tag: nor has OneLibrary's, which
    // the same export wrote.
    const bool untagged = std::all_of(rekordbox.begin(), rekordbox.end(),
                                      [](const domain::Track &track) { return track.myTags.none(); });
    const bool had = tags.recorded.recorded || tags.recorded.interrupted || !tags.lists.empty() || !tags.cannot.empty();
    if (untagged && !had) {
        return nullptr;
    }
    auto out = std::make_shared<domain::TagPlanInput>();
    out->cannot = tags.cannot;
    std::map<std::string, domain::MyTags> oneLibrary;  // by path on the stick
    if (tags.readOneLibrary && out->cannot.empty()) {
        try {
            const std::vector<domain::Track> tracks = tags.readOneLibrary();
            out->oneLibrary = vocabularyOf(tracks);
            for (const domain::Track &track : tracks) {
                const auto [at, added] = oneLibrary.emplace(stickRelativePathOf(track.filePath, facts.stickRoot), track.myTags);
                if (!added) {
                    domain::foldMyTags(at->second, track.myTags);
                }
            }
        } catch (const std::exception &e) {
            out->cannot = std::string("OneLibrary on this stick could not be read (") + e.what()
                + "), so Seabass cannot tell which My Tags a track has, and leaves them as they are. Export to this stick "
                  "again from rekordbox, then open this page again";
        }
    }
    out->exportExt = vocabularyOf(rekordbox);
    out->lists = tags.lists;
    out->members = tags.members;
    for (const domain::PlaylistInfo &playlist : facts.rekordboxPlaylists) {
        if (playlist.parentId == 0) {
            out->rekordboxTopTitles.push_back(playlist.titles.empty() ? playlist.name : playlist.titles.front());
        }
    }

    const auto keyOf = trackKeyFunction(facts.trackKeys);
    std::map<const domain::Track *, const domain::Track *> pairOf;
    for (const auto &[r, e] : engineUpdatePairs(rekordbox, engine, facts)) {
        pairOf.emplace(r, e);
    }
    std::map<std::string, int> rekordboxRows;
    std::map<std::string, std::vector<std::int64_t>> engineRows;
    for (const domain::Track &track : rekordbox) {
        ++rekordboxRows[keyOf(stickRelativePathOf(track.filePath, facts.stickRoot))];
    }
    for (const domain::Track &track : engine) {
        if (track.streamingSource.empty()) {
            engineRows[keyOf(stickRelativePathOf(track.filePath, facts.stickRoot))].push_back(numberOf(track.sourceId));
        }
    }
    const auto unsure = [&](const std::string &key) {
        return key.empty() || (facts.trackKeys && facts.trackKeys->unsure().contains(key)) || facts.twoTracksKeys.contains(key)
            || facts.notToldKeys.contains(key);
    };
    for (const auto &[key, ids] : engineRows) {
        if (unsure(key) || ids.size() > 1) {
            out->notTold.insert(ids.begin(), ids.end());
        }
    }
    std::set<std::string> recorded;  // the paths the record lists
    if (facts.baseline) {
        for (const auto &track : facts.baseline->tracks) {
            recorded.insert(track.stickRelativePath);
        }
    }
    out->recorded.recorded = tags.recorded.recorded;
    out->recorded.interrupted = tags.recorded.interrupted;
    out->recorded.vocabulary = tags.recorded.vocabulary;
    if (tags.recorded.interrupted && tags.recorded.playlists) {
        // Of a library that is no longer there the ids say nothing.
        out->recordedAs.emplace();
        for (const domain::EngineTagList &list : tags.lists) {
            if (const auto was = tags.recorded.playlists->find(list.id); was != tags.recorded.playlists->end()) {
                out->recordedAs->insert(*was);
            }
        }
    }
    for (const auto &[path, names] : tags.recorded.tagsOf) {
        if (recorded.contains(path)) {
            out->recorded.tagsOf.emplace(path, names);
        }
    }

    for (const domain::Track &track : engine) {
        const std::string path = stickRelativePathOf(track.filePath, facts.stickRoot);
        const auto tagged = out->recorded.tagsOf.find(path);
        if (track.streamingSource.empty() && tagged != out->recorded.tagsOf.end() && !rekordboxRows.contains(keyOf(path))) {
            out->removedFromRekordbox.emplace(numberOf(track.sourceId), tagged->second);
        }
    }

    for (const domain::Track &track : rekordbox) {
        domain::TagPlanInput::File file;
        file.path = stickRelativePathOf(track.filePath, facts.stickRoot);
        file.pathKey = keyOf(file.path);
        const auto pair = pairOf.find(&track);
        const domain::Track *row = pair == pairOf.end() ? nullptr : pair->second;
        const auto rows = engineRows.find(file.pathKey);
        if (unsure(file.pathKey) || rekordboxRows[file.pathKey] > 1 || (rows != engineRows.end() && rows->second.size() > 1)
            || (!row && rows != engineRows.end())) {
            // Whose tags these are cannot be told.
            if (row) {
                out->notTold.insert(numberOf(row->sourceId));
            }
            if (rows != engineRows.end()) {
                out->notTold.insert(rows->second.begin(), rows->second.end());
            }
            continue;
        }
        file.filePath = track.filePath;
        file.title = track.title.empty() ? track.filename : track.title;
        file.place = numberOf(track.sourceId);
        file.apart = file.pathKey != normalizedPathKey(file.path);
        if (row) {
            file.engineFile = row->filePath;
            file.engineId = numberOf(row->sourceId);
        }
        file.tags = track.myTags;
        if (const auto other = oneLibrary.find(file.path); other != oneLibrary.end()) {
            domain::foldMyTags(file.tags, other->second);
        }
        out->files.push_back(std::move(file));
    }
    // A stick without exportExt.pdb, and none in OneLibrary either.
    if (!had && out->cannot.empty()
        && std::all_of(out->files.begin(), out->files.end(), [](const domain::TagPlanInput::File &file) {
               return file.tags.tags.empty() && !file.tags.unread();
           })) {
        return nullptr;
    }
    return out;
}

}  // namespace seabass::application
