// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/recorded_my_tags.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <utility>

namespace seabass::infrastructure::local
{

namespace
{

template<typename Number>
std::optional<Number> numberIn(const std::string &text)
{
    Number value = 0;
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
    std::map<GenreTrack, std::set<domain::MyTagName>> out;
    for (const GenreTrack &track : recordTracks) {
        const std::string &path = track.second;
        if (path.empty()) {
            continue;
        }
        if (const auto now = after.agreed.find(path); now != after.agreed.end()) {
            out[track] = now->second;
        } else if (after.forgotten.count(path) == 0) {
            if (const auto was = before.tagsOf.find(path); was != before.tagsOf.end()) {
                out[track] = was->second;
            }
        }
    }
    return out;
}

std::vector<BaselineMoreKind> tagKinds(const std::vector<GenreTrack> &recordTracks, const BaselineMoreReading &before,
                                       const TagsAfterCommit &after)
{
    BaselineMoreKind tags{std::string(MyTagsKind), {}};
    for (const auto &[track, names] : tagsToRecord(recordTracks, recordedMyTags(before), after)) {
        BaselineMoreLine line;
        line.kind = tags.kind;
        line.pathKey = track.first;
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
    return {std::move(tags), std::move(vocabulary), {std::string(MyTagsBeingWrittenKind), {}}};
}

bool noteTagsBeingWritten(const std::filesystem::path &stickRoot,
                          const std::function<void(const std::string &)> &beforeWrite, std::string *error)
{
    if (recordedMyTags(stickRoot).interrupted) {
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }
    BaselineMoreLine line;
    line.kind = std::string(MyTagsBeingWrittenKind);
    return writeRekordboxBaselineMoreKind(stickRoot, MyTagsBeingWrittenKind, {line}, beforeWrite, error);
}

}  // namespace seabass::infrastructure::local
