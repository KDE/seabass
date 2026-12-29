// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/deleted_tracks_record.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <system_error>

#include "application/path_key.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"

namespace seabass::infrastructure::local
{

namespace
{

// After the pathKey. The path is the file's exact one from the stick root:
// two files whose names differ only in how an accent is written share a
// pathKey (#473).
enum Field : std::size_t { Date, Artist, Title, Length, Path, FieldCount };

std::optional<domain::DeletedTrack> trackOf(const BaselineMoreLine &line)
{
    if (line.kind != DeletedKind || line.bound || line.fields.size() < FieldCount || line.fields[Path].empty()) {
        return std::nullopt;
    }
    domain::DeletedTrack track;
    track.date = line.fields[Date];
    track.artist = line.fields[Artist];
    track.title = line.fields[Title];
    track.stickRelativePath = line.fields[Path];
    // Whole seconds; anything else is a length that is not known.
    std::int64_t seconds = 0;
    const std::string &text = line.fields[Length];
    const auto result = std::from_chars(text.data(), text.data() + text.size(), seconds);
    if (result.ec == std::errc() && result.ptr == text.data() + text.size() && seconds > 0) {
        track.lengthSeconds = static_cast<double>(seconds);
    }
    return track;
}

BaselineMoreLine lineOf(const domain::DeletedTrack &track)
{
    BaselineMoreLine line;
    line.kind = std::string(DeletedKind);
    line.pathKey = application::normalizedPathKey(track.stickRelativePath);
    line.fields = {track.date, track.artist, track.title, std::to_string(std::llround(std::max(0.0, track.lengthSeconds))),
                   track.stickRelativePath};
    return line;
}

// The companion for its free lines: they count whatever the record is, so
// that is not read.
BaselineMoreReading readFreeLines(const std::filesystem::path &stickRoot)
{
    return readRekordboxBaselineMore(stickRoot, std::nullopt, std::string());
}

// The d lines of the companion without those of `files`.
std::vector<BaselineMoreLine> linesWithout(const BaselineMoreReading &reading, const DeletedFiles &files)
{
    std::vector<BaselineMoreLine> lines = reading.countedLines(DeletedKind);
    std::erase_if(lines, [&](const BaselineMoreLine &line) {
        const auto track = trackOf(line);
        return track && files.holds(track->stickRelativePath);
    });
    return lines;
}

std::atomic<std::uint64_t> keysComputed{0};

std::string keyOf(const std::string &path)
{
    ++keysComputed;
    return application::normalizedPathKey(path);
}

}  // namespace

void DeletedFiles::add(const std::string &stickRelativePath)
{
    m_byKey[keyOf(stickRelativePath)].push_back(stickRelativePath);
}

bool DeletedFiles::holds(const std::string &stickRelativePath) const
{
    if (m_byKey.empty()) {
        return false;
    }
    const auto at = m_byKey.find(keyOf(stickRelativePath));
    return at != m_byKey.end() && std::any_of(at->second.begin(), at->second.end(), [&](const std::string &path) {
        return !domain::accentsWrittenOtherwise(path, stickRelativePath);
    });
}

std::uint64_t DeletedFiles::keysComputedForTesting()
{
    return keysComputed.load();
}

std::vector<domain::DeletedTrack> deletedTracks(const BaselineMoreReading &reading)
{
    std::vector<domain::DeletedTrack> tracks;
    for (const BaselineMoreLine &line : reading.countedLines(DeletedKind)) {
        if (auto track = trackOf(line)) {
            tracks.push_back(std::move(*track));
        }
    }
    return tracks;
}

std::vector<domain::DeletedTrack> deletedTracks(const std::filesystem::path &stickRoot)
{
    return deletedTracks(readFreeLines(stickRoot));
}

bool noteTracksDeleted(const std::filesystem::path &stickRoot, const std::vector<domain::DeletedTrack> &tracks,
                       const std::function<void(const std::string &)> &beforeWrite, std::string *error, bool *replacedDamaged)
{
    DeletedFiles files;
    for (const auto &track : tracks) {
        files.add(track.stickRelativePath);
    }
    // A companion that does not read has no lines here, and the writer
    // refuses to replace one that may still hold some.
    const BaselineMoreReading reading = readFreeLines(stickRoot);
    std::vector<BaselineMoreKind> kinds{{std::string(DeletedKind), linesWithout(reading, files)}};
    for (const auto &track : tracks) {
        kinds.front().lines.push_back(lineOf(track));
    }
    // Its tags go with it (#369): another file may come to its path.
    if (auto tags = tagLinesOf(reading, [&](const std::string &path) { return !files.holds(path); })) {
        kinds.push_back(std::move(*tags));
    }
    BaselineMoreWriteNote note;
    const bool written = writeRekordboxBaselineMoreKinds(stickRoot, kinds, beforeWrite, error, &note);
    if (replacedDamaged) {
        *replacedDamaged = written && note.replacedDamaged;
    }
    return written;
}

bool forgetTrackDeleted(const std::filesystem::path &stickRoot, const std::string &stickRelativePath,
                        const std::function<void(const std::string &)> &beforeWrite, std::string *error)
{
    const BaselineMoreReading reading = readFreeLines(stickRoot);
    DeletedFiles file;
    file.add(stickRelativePath);
    const std::vector<BaselineMoreLine> lines = linesWithout(reading, file);
    if (lines.size() == reading.countedLines(DeletedKind).size()) {
        return true;
    }
    return writeRekordboxBaselineMoreKind(stickRoot, DeletedKind, lines, beforeWrite, error);
}

bool settleLostDeletions(const std::filesystem::path &stickRoot, const std::vector<domain::DeletedTrack> &leftOut,
                         const std::function<void(const std::string &)> &beforeWrite, std::string *error)
{
    return (leftOut.empty() || noteTracksDeleted(stickRoot, leftOut, beforeWrite, error))
        && writeRekordboxBaselineMoreKind(stickRoot, DeletionsLostKind, {}, beforeWrite, error);
}

}  // namespace seabass::infrastructure::local
