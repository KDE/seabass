// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/recorded_my_tags.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <type_traits>
#include <utility>

#include "application/path_key.hpp"

namespace seabass::infrastructure::local
{

namespace
{

template<typename Number>
std::optional<Number> numberIn(const std::string &text)
{
    static_assert(std::is_integral_v<Number>);
    Number value = 0;
    // charconv-ok: Number is an integer, asserted above (no_float_charconv_test cannot see a template's type)
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::string textOf(const std::optional<std::uint32_t> &id)
{
    return id ? std::to_string(*id) : std::string();
}

// The tags of an m line; nullopt when it is not to be believed. Fields after
// the tags are a later Seabass's.
std::optional<std::set<domain::MyTagName>> tagsIn(const BaselineMoreLine &line)
{
    if (line.fields.size() < 2 || line.fields[0].empty()) {
        return std::nullopt;
    }
    const auto count = numberIn<std::size_t>(line.fields[1]);
    if (!count || *count > (line.fields.size() - 2) / 2) {
        return std::nullopt;
    }
    std::set<domain::MyTagName> tags;
    for (std::size_t i = 0; i < *count; ++i) {
        tags.insert({line.fields[2 + 2 * i], line.fields[3 + 2 * i]});
    }
    return tags;
}

std::optional<domain::RecordedMyTag> vocabularyEntryIn(const BaselineMoreLine &line)
{
    if (line.fields.size() < 3) {
        return std::nullopt;
    }
    const auto categoryId = numberIn<std::uint32_t>(line.fields[1]);
    if (!categoryId) {
        return std::nullopt;
    }
    domain::RecordedMyTag entry;
    entry.categoryId = *categoryId;
    entry.tag.category = line.fields[2];
    if (line.fields[0] == "c") {
        entry.isCategory = true;
        return entry;
    }
    if (line.fields[0] != "t" || line.fields.size() < 6) {
        return std::nullopt;
    }
    entry.tag.name = line.fields[3];
    entry.exportExtId = numberIn<std::uint32_t>(line.fields[4]);
    entry.oneLibraryId = numberIn<std::uint32_t>(line.fields[5]);
    return entry;
}

BaselineMoreLine lineOf(const domain::RecordedMyTag &entry)
{
    BaselineMoreLine line;
    line.kind = std::string(MyTagVocabularyKind);
    line.fields = {entry.isCategory ? "c" : "t", std::to_string(entry.categoryId), entry.tag.category};
    if (!entry.isCategory) {
        line.fields.push_back(entry.tag.name);
        line.fields.push_back(textOf(entry.exportExtId));
        line.fields.push_back(textOf(entry.oneLibraryId));
    }
    return line;
}

std::optional<std::map<std::int64_t, domain::MyTagName>> playlistsIn(const BaselineMoreLine &line)
{
    const auto count = line.fields.empty() ? std::nullopt : numberIn<std::size_t>(line.fields[0]);
    if (!count || *count > (line.fields.size() - 1) / 3) {
        return std::nullopt;
    }
    std::map<std::int64_t, domain::MyTagName> out;
    for (std::size_t i = 0; i < *count; ++i) {
        const auto id = numberIn<std::int64_t>(line.fields[1 + 3 * i]);
        if (!id || !out.emplace(*id, domain::MyTagName{line.fields[2 + 3 * i], line.fields[3 + 3 * i]}).second) {
            return std::nullopt;
        }
    }
    return out;
}

BaselineMoreLine beingWrittenLine(const std::map<std::int64_t, domain::MyTagName> &playlists)
{
    BaselineMoreLine line;
    line.kind = std::string(MyTagsBeingWrittenKind);
    line.fields = {std::to_string(playlists.size())};
    for (const auto &[id, tag] : playlists) {
        line.fields.push_back(std::to_string(id));
        line.fields.push_back(tag.category);
        line.fields.push_back(tag.name);
    }
    return line;
}

// The free lines count whatever the record is, so it is not read.
BaselineMoreReading readFreeLines(const std::filesystem::path &stickRoot)
{
    return readRekordboxBaselineMore(stickRoot, std::nullopt, std::string());
}

}  // namespace

domain::RecordedMyTags recordedMyTags(const BaselineMoreReading &reading)
{
    domain::RecordedMyTags out;
    if (reading.companion != BaselineMoreReading::File::Read) {
        return out;
    }
    std::set<std::string> seen;
    for (const BaselineMoreLine &line : reading.lines) {
        if (line.bound) {
            continue;
        }
        if (line.kind == MyTagsBeingWrittenKind) {
            // Two notes: neither's names are believed.
            out.playlists = out.interrupted ? std::nullopt : playlistsIn(line);
            out.interrupted = true;
        } else if (line.kind == MyTagVocabularyKind) {
            if (auto entry = vocabularyEntryIn(line)) {
                out.recorded = true;
                out.vocabulary.push_back(std::move(*entry));
            }
        } else if (line.kind == MyTagsKind) {
            out.recorded = true;
            if (line.fields.empty()) {
                continue;
            }
            const std::string &path = line.fields[0];
            auto tags = tagsIn(line);
            if (!seen.insert(path).second) {
                out.tagsOf.erase(path);  // two lines for one file: neither is believed
            } else if (tags) {
                out.tagsOf.emplace(path, std::move(*tags));
            }
        }
    }
    return out;
}

domain::RecordedMyTags recordedMyTags(const std::filesystem::path &stickRoot)
{
    return recordedMyTags(readFreeLines(stickRoot));
}

std::map<GenreTrack, std::set<domain::MyTagName>> tagsToRecord(const std::vector<GenreTrack> &recordTracks,
                                                               const domain::RecordedMyTags &before,
                                                               const TagsAfterCommit &after)
{
    // Files spoken of under one spelling, for a record that has another.
    std::set<std::string> spokenOf;
    for (const auto &[path, tags] : after.agreed) {
        spokenOf.insert(application::normalizedPathKey(path));
    }
    for (const std::string &path : after.forgotten) {
        spokenOf.insert(application::normalizedPathKey(path));
    }
    std::map<GenreTrack, std::set<domain::MyTagName>> out;
    for (const GenreTrack &track : recordTracks) {
        const std::string &path = track.second;
        if (path.empty()) {
            continue;
        }
        if (const auto now = after.agreed.find(path); now != after.agreed.end()) {
            out[track] = now->second;
            continue;
        }
        if (after.afterInterrupted || after.forgotten.count(path) != 0) {
            continue;
        }
        const auto was = before.tagsOf.find(path);
        if (was != before.tagsOf.end()
            && (after.apartPaths.count(path) != 0 || spokenOf.count(application::normalizedPathKey(path)) == 0)) {
            out[track] = was->second;
        }
    }
    return out;
}

std::optional<BaselineMoreKind> tagLinesOf(const BaselineMoreReading &reading,
                                           const std::function<bool(const std::string &)> &keep)
{
    BaselineMoreKind kept{std::string(MyTagsKind), {}};
    bool all = true;
    for (const BaselineMoreLine &line : reading.countedLines(MyTagsKind)) {
        if (!line.fields.empty() && keep(line.fields[0])) {
            kept.lines.push_back(line);
        } else {
            all = false;
        }
    }
    return all ? std::nullopt : std::optional(std::move(kept));
}

std::vector<BaselineMoreKind> tagKinds(const std::vector<GenreTrack> &recordTracks, const BaselineMoreReading &before,
                                       const TagsAfterCommit &after)
{
    BaselineMoreKind tags{std::string(MyTagsKind), {}};
    for (const auto &[track, names] : tagsToRecord(recordTracks, recordedMyTags(before), after)) {
        BaselineMoreLine line;
        line.kind = tags.kind;
        line.fields = {track.second, std::to_string(names.size())};
        for (const domain::MyTagName &tag : names) {
            line.fields.push_back(tag.category);
            line.fields.push_back(tag.name);
        }
        tags.lines.push_back(std::move(line));
    }
    BaselineMoreKind vocabulary{std::string(MyTagVocabularyKind), {}};
    if (after.vocabulary) {
        for (const domain::RecordedMyTag &entry : *after.vocabulary) {
            vocabulary.lines.push_back(lineOf(entry));
        }
    } else {
        vocabulary.lines = before.countedLines(MyTagVocabularyKind);
    }
    BaselineMoreKind beingWritten{std::string(MyTagsBeingWrittenKind), {}};
    if (after.stillOpen) {
        beingWritten.lines.push_back(beingWrittenLine(after.playlists));
    }
    return {std::move(tags), std::move(vocabulary), std::move(beingWritten)};
}

bool noteTagsBeingWritten(const std::filesystem::path &stickRoot,
                          const std::map<std::int64_t, domain::MyTagName> &playlists,
                          const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                          BaselineMoreWriteNote *note)
{
    const domain::RecordedMyTags before = recordedMyTags(stickRoot);
    std::map<std::int64_t, domain::MyTagName> names = playlists;
    if (before.playlists) {
        names = *before.playlists;
        std::erase_if(names, [&](const auto &entry) { return !playlists.contains(entry.first); });
    }
    if (before.interrupted && (!before.playlists || names == *before.playlists)) {
        if (error != nullptr) {
            error->clear();
        }
        if (note != nullptr) {
            *note = {};
        }
        return true;
    }
    return writeRekordboxBaselineMoreKind(stickRoot, MyTagsBeingWrittenKind, {beingWrittenLine(names)}, beforeWrite, error,
                                          note);
}

}  // namespace seabass::infrastructure::local
