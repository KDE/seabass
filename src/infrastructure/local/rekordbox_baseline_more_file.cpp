// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/rekordbox_baseline_more_file.hpp"

#include <charconv>
#include <fstream>
#include <set>
#include <stdexcept>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;
using stick_backup::escapeManifestField;
using stick_backup::unescapeManifestField;

constexpr std::string_view Magic = "seabass-rekordbox-baseline-more";
constexpr std::string_view TrailerPrefix = "#sha256\t";
// Who wrote it, for a person reading it with zcat. Not read back for
// anything.
constexpr std::string_view Writer = "Seabass";
// The record's limit: the companion holds less than the record does.
constexpr std::size_t MaxInflatedBytes = 128u * 1024u * 1024u;

std::vector<std::string_view> splitTabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        if (tab == std::string_view::npos) {
            fields.push_back(line.substr(start));
            return fields;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
}

bool isKindName(std::string_view kind)
{
    if (kind.empty()) {
        return false;
    }
    for (const char c : kind) {
        if (c < 'a' || c > 'z') {
            return false;
        }
    }
    return true;
}

// The companion's text, parsed. `otherVersion`: refused for its version
// alone, a newer Seabass's file.
struct Parsed
{
    std::string boundToHash;
    std::string writer;
    std::vector<BaselineMoreLine> lines;
};

std::optional<Parsed> parseText(std::string_view text, std::string *problem, bool *otherVersion)
{
    *otherVersion = false;
    if (text.empty() || text.back() != '\n') {
        *problem = "it does not end with a newline (truncated)";
        return std::nullopt;
    }
    std::size_t trailerStart = text.size() >= 2 ? text.rfind('\n', text.size() - 2) : std::string_view::npos;
    trailerStart = trailerStart == std::string_view::npos ? 0 : trailerStart + 1;
    const std::string_view trailer = text.substr(trailerStart, text.size() - 1 - trailerStart);
    if (trailer.substr(0, TrailerPrefix.size()) != TrailerPrefix) {
        *problem = "it has no #sha256 line (truncated)";
        return std::nullopt;
    }
    const std::optional<hashing::Sha256Digest> claimed = hashing::digestFromHex(trailer.substr(TrailerPrefix.size()));
    if (!claimed) {
        *problem = "its #sha256 line is malformed";
        return std::nullopt;
    }
    const std::string_view body = text.substr(0, trailerStart);
    if (hashing::Sha256::of(body) != *claimed) {
        *problem = "its contents do not match its #sha256 line";
        return std::nullopt;
    }
    if (body.empty()) {
        *problem = "it has no header";
        return std::nullopt;
    }

    Parsed parsed;
    std::size_t lineStart = 0;
    std::size_t lineNumber = 0;
    while (lineStart < body.size()) {
        const std::size_t lineEnd = body.find('\n', lineStart);
        const std::string_view line = body.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        ++lineNumber;
        const std::vector<std::string_view> f = splitTabs(line);
        const auto fail = [&](const std::string &what) {
            *problem = "line " + std::to_string(lineNumber) + ": " + what;
            return std::nullopt;
        };
        if (lineNumber == 1) {
            if (f[0] != Magic) {
                return fail("it is not the companion of a Seabass rekordbox record");
            }
            int version = 0;
            const auto result = f.size() < 2 ? std::from_chars_result{nullptr, std::errc::invalid_argument}
                                             : std::from_chars(f[1].data(), f[1].data() + f[1].size(), version);
            if (f.size() < 2 || result.ec != std::errc() || result.ptr != f[1].data() + f[1].size()
                || version != RekordboxBaselineMoreFormatVersion) {
                *otherVersion = f.size() >= 2;
                return fail("it is format version " + (f.size() < 2 ? std::string("(none)") : std::string(f[1]))
                            + ", this Seabass reads version " + std::to_string(RekordboxBaselineMoreFormatVersion)
                            + " only");
            }
            if (f.size() < 4) {
                return fail("its header has " + std::to_string(f.size()) + " fields, not 4");
            }
            if (!f[2].empty()) {
                const auto digest = hashing::digestFromHex(f[2]);
                if (!digest) {
                    return fail("its header's record hash is malformed");
                }
                parsed.boundToHash = hashing::toHex(*digest);
            }
            std::optional<std::string> writer = unescapeManifestField(f[3]);
            if (!writer) {
                return fail("its header's writer is badly escaped");
            }
            parsed.writer = std::move(*writer);
            continue;
        }
        if (f.size() < 3 || f[0].empty()) {
            return fail("a line without kind, binding and pathKey");
        }
        if (f[1] != "b" && f[1] != "f") {
            return fail("a binding other than b and f");
        }
        BaselineMoreLine out;
        out.kind = std::string(f[0]);
        out.bound = f[1] == "b";
        std::optional<std::string> pathKey = unescapeManifestField(f[2]);
        if (!pathKey) {
            return fail("a badly escaped pathKey");
        }
        out.pathKey = std::move(*pathKey);
        for (std::size_t i = 3; i < f.size(); ++i) {
            std::optional<std::string> field = unescapeManifestField(f[i]);
            if (!field) {
                return fail("a badly escaped field");
            }
            out.fields.push_back(std::move(*field));
        }
        out.raw = std::string(line);
        parsed.lines.push_back(std::move(out));
    }
    return parsed;
}

// The companion as it is on the stick: nullopt with `error` empty when there
// is none, with `error` set when it is refused. `unreadable`: refused
// because it could not be read (looked at, opened, read to the end), not
// because what was read is wrong; its lines may still be good.
std::optional<Parsed> readCompanion(const fs::path &stickRoot, std::string *error, bool *otherVersion,
                                    bool *unreadable)
{
    *otherVersion = false;
    *unreadable = false;
    error->clear();
    const fs::path file = paths::stickRekordboxBaselineMore(stickRoot);
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return std::nullopt;
    }
    if (ec) {
        *error = pathToUtf8(file) + ": cannot look at it (" + ec.message() + ")";
        *unreadable = true;
        return std::nullopt;
    }
    if (status.type() != fs::file_type::regular) {
        *error = pathToUtf8(file) + ": it is not a regular file";
        *unreadable = true;
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        *error = pathToUtf8(file) + ": cannot open it";
        *unreadable = true;
        return std::nullopt;
    }
    std::string text;
    std::string problem;
    if (!gunzip(in, false, MaxInflatedBytes, &text, &problem)) {
        *error = pathToUtf8(file) + ": " + problem;
        // badbit: the stream itself failed (an I/O error), which is not a
        // file that stops short or holds the wrong bytes.
        *unreadable = in.bad();
        return std::nullopt;
    }
    std::optional<Parsed> parsed = parseText(text, &problem, otherVersion);
    if (!parsed) {
        *error = pathToUtf8(file) + ": " + problem;
    }
    return parsed;
}

std::string serializeLine(const BaselineMoreLine &line)
{
    std::string out = line.kind + '\t' + (line.bound ? "b" : "f") + '\t' + escapeManifestField(line.pathKey);
    for (const std::string &field : line.fields) {
        out += '\t' + escapeManifestField(field);
    }
    return out;
}

}  // namespace

bool BaselineMoreReading::kindRecorded(std::string_view kind) const
{
    if (kind == GenreKind) {
        return boundLinesCount();
    }
    if (kind == DeletedKind) {
        return companion == File::Read;
    }
    return false;
}

std::vector<BaselineMoreLine> BaselineMoreReading::countedLines(std::string_view kind) const
{
    std::vector<BaselineMoreLine> out;
    for (const BaselineMoreLine &line : lines) {
        if (line.kind == kind && counts(line)) {
            out.push_back(line);
        }
    }
    return out;
}

BaselineMoreReading readRekordboxBaselineMore(const std::filesystem::path &stickRoot)
{
    std::string recordError;
    std::optional<std::string> hash;
    try {
        hash = readRekordboxBaselineHash(stickRoot, &recordError);
    } catch (const std::exception &e) {
        recordError = pathToUtf8(paths::stickRekordboxBaseline(stickRoot)) + ": " + e.what();
    }
    return readRekordboxBaselineMore(stickRoot, hash, recordError);
}

BaselineMoreReading readRekordboxBaselineMore(const std::filesystem::path &stickRoot,
                                              const std::optional<std::string> &recordHash,
                                              const std::string &recordError)
{
    BaselineMoreReading reading;
    std::string companionError;
    bool otherVersion = false;
    bool unreadable = false;
    std::optional<Parsed> parsed;
    try {
        parsed = readCompanion(stickRoot, &companionError, &otherVersion, &unreadable);
    } catch (const std::exception &e) {
        companionError = pathToUtf8(paths::stickRekordboxBaselineMore(stickRoot)) + ": " + e.what();
        unreadable = true;  // not read to the end: not known to be damaged
    }
    if (parsed) {
        reading.companion = BaselineMoreReading::File::Read;
        reading.boundToHash = std::move(parsed->boundToHash);
        reading.writer = std::move(parsed->writer);
        reading.lines = std::move(parsed->lines);
    } else if (!companionError.empty()) {
        reading.companion = BaselineMoreReading::File::Damaged;
        reading.error = companionError;
        reading.companionUnreadable = unreadable;
        reading.companionOtherVersion = otherVersion;
    }

    if (recordHash) {
        reading.record = BaselineMoreReading::File::Read;
        reading.recordHash = *recordHash;
    } else if (!recordError.empty()) {
        reading.record = BaselineMoreReading::File::Damaged;
        reading.error += (reading.error.empty() ? "" : "; ") + recordError;
    }
    return reading;
}

RecordedGenres recordedGenres(const BaselineMoreReading &reading)
{
    RecordedGenres out;
    if (!reading.kindRecorded(GenreKind)) {
        return out;
    }
    out.recorded = true;
    // Keyed by pathKey and the exact path, byte for byte: no Unicode form,
    // no case folded. A file asked under another spelling has no line.
    std::set<GenreTrack> twice;
    for (const BaselineMoreLine &line : reading.lines) {
        // fields: genre, stickRelativePath, and what a later Seabass adds.
        if (line.kind != GenreKind || !line.bound || line.pathKey.empty() || line.fields.size() < 2
            || line.fields[1].empty()) {
            continue;
        }
        const GenreTrack track{line.pathKey, line.fields[1]};
        if (twice.count(track) != 0) {
            continue;
        }
        if (!out.byTrack.emplace(track, line.fields[0]).second) {
            // Two lines for one file: neither is believed.
            out.byTrack.erase(track);
            twice.insert(track);
        }
    }
    return out;
}

bool writeRekordboxBaselineMoreKind(const std::filesystem::path &stickRoot, std::string_view kind,
                                    const std::vector<BaselineMoreLine> &lines,
                                    const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                    BaselineMoreWriteNote *note)
{
    return writeRekordboxBaselineMoreKinds(stickRoot, {BaselineMoreKind{std::string(kind), lines}}, beforeWrite, error,
                                           note);
}

bool writeRekordboxBaselineMoreKinds(const std::filesystem::path &stickRoot, const std::vector<BaselineMoreKind> &kinds,
                                     const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                     BaselineMoreWriteNote *note)
{
    if (error == nullptr) {
        throw std::invalid_argument("the record companion writer: the error out-parameter is required");
    }
    if (!beforeWrite) {
        throw std::invalid_argument("the record companion writer: the beforeWrite hook is required");
    }
    error->clear();
    BaselineMoreWriteNote ignored;
    BaselineMoreWriteNote &said = note != nullptr ? *note : ignored;
    said = {};
    const fs::path file = paths::stickRekordboxBaselineMore(stickRoot);
    const std::string fileText = pathToUtf8(file);
    const auto refuse = [&](const std::string &why) {
        *error = fileText + ": not written: " + why;
        return false;
    };

    // The lines as given.
    bool anyBound = false;
    std::set<std::string> replaced;
    std::set<GenreTrack> genreTracks;
    for (const auto &[kind, lines] : kinds) {
        if (!isKindName(kind)) {
            return refuse("the kind \"" + escapeManifestField(kind) + "\" is not lowercase letters");
        }
        if (!replaced.insert(kind).second) {
            return refuse("the kind \"" + kind + "\" is given twice");
        }
        for (const BaselineMoreLine &line : lines) {
            if (line.kind != kind) {
                return refuse("a line of kind \"" + escapeManifestField(line.kind) + "\" among the lines of \"" + kind
                              + "\"");
            }
            anyBound = anyBound || line.bound;
            if (line.bound && (kind == MyTagsKind || kind == MyTagVocabularyKind || kind == MyTagsBeingWrittenKind)) {
                return refuse("a My Tags line is free, never bound");
            }
            if (kind == GenreKind) {
                if (line.pathKey.empty() || !line.bound || line.fields.size() != 2 || line.fields[1].empty()) {
                    return refuse("a genre line needs a pathKey, the binding b, a genre and a path");
                }
                if (!genreTracks.insert({line.pathKey, line.fields[1]}).second) {
                    return refuse("two genre lines for " + line.fields[1]);
                }
            }
        }
    }

    // The record it binds to, as it is on the stick now.
    std::string problem;
    const std::optional<std::string> recordHash = readRekordboxBaselineHash(stickRoot, &problem);
    if (!recordHash && !problem.empty()) {
        return refuse("the record beside it cannot be read: " + problem);
    }
    const std::string hash = recordHash.value_or(std::string());
    if (anyBound && hash.empty()) {
        return refuse("the stick has no record for its bound lines to belong to");
    }

    // Everything already there, of other kinds.
    bool otherVersion = false;
    bool unreadable = false;
    const std::optional<Parsed> existing = readCompanion(stickRoot, &problem, &otherVersion, &unreadable);
    if (!existing && !problem.empty()) {
        if (otherVersion) {
            return refuse("the companion there is of another version (" + problem + ")");
        }
        if (unreadable) {
            // Not read is not damaged: its d lines and unknown free lines
            // may be good, and replacing it would lose them.
            return refuse("the companion there cannot be read (" + problem + ")");
        }
        said.replacedDamaged = true;
        said.damage = problem;
    }
    // A record that is not the one the file was written with: what its b
    // lines describe is not what the record describes now.
    const bool stale = existing && (existing->boundToHash != hash || hash.empty());

    std::string out;
    out += Magic;
    out += '\t' + std::to_string(RekordboxBaselineMoreFormatVersion);
    out += '\t' + hash;
    out += '\t' + escapeManifestField(std::string(Writer));
    out += '\n';
    if (existing) {
        for (const BaselineMoreLine &line : existing->lines) {
            if (replaced.count(line.kind) != 0) {
                continue;
            }
            if (stale && line.bound) {
                ++said.staleBoundDropped;
                continue;
            }
            out += line.raw;
            out += '\n';
        }
    }
    if (said.replacedDamaged && replaced.count(std::string(DeletionsLostKind)) == 0) {
        BaselineMoreLine lost;
        lost.kind = std::string(DeletionsLostKind);
        out += serializeLine(lost);
        out += '\n';
    }
    for (const BaselineMoreKind &kind : kinds) {
        for (const BaselineMoreLine &line : kind.lines) {
            out += serializeLine(line);
            out += '\n';
        }
    }
    if (out.size() > MaxInflatedBytes) {
        // The reader refuses more; written, the file would record nothing.
        return refuse("it would hold more than the reader takes");
    }
    const hashing::Sha256Digest digest = hashing::Sha256::of(out);
    out += TrailerPrefix;
    out += hashing::toHex(digest);
    out += '\n';

    const std::optional<std::string> compressed = gzipBytes(out, &problem);
    if (!compressed) {
        return refuse(problem);
    }
    // Never create a stick root (the record's rule).
    std::error_code ec;
    if (!fs::is_directory(stickRoot, ec)) {
        return refuse("the stick root " + pathToUtf8(stickRoot) + " is not a directory");
    }
    // The root as it was looked at: a stick pulled from here on is not
    // made again on the computer's own disk (makeFolderOnStick).
    const paths::FolderIdentity root = paths::folderIdentityOf(stickRoot);

    beforeWrite(fileText);

    if (!paths::makeFolderOnStick(paths::stickDir(stickRoot), stickRoot, ec, &root)) {
        if (!ec) {
            ec = std::make_error_code(std::errc::no_such_device);
        }
        return refuse("cannot create its directory (" + ec.message() + ")");
    }
    if (!writeFileDurablyAtomic(fileText, *compressed)) {
        *error = fileText + ": the write failed; the previous file, if any, is unchanged";
        return false;
    }
    return true;
}

namespace
{

std::vector<BaselineMoreLine> genreLines(const std::map<GenreTrack, std::string> &genreByTrack)
{
    std::vector<BaselineMoreLine> lines;
    lines.reserve(genreByTrack.size());
    for (const auto &[track, genre] : genreByTrack) {
        lines.push_back({std::string(GenreKind), true, track.first, {genre, track.second}, {}});
    }
    return lines;
}

}  // namespace

bool writeRekordboxBaselineGenres(const std::filesystem::path &stickRoot,
                                  const std::map<GenreTrack, std::string> &genreByTrack,
                                  const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                                  BaselineMoreWriteNote *note)
{
    return writeRekordboxBaselineMoreKind(stickRoot, GenreKind, genreLines(genreByTrack), beforeWrite, error, note);
}

CountedGenres countedGenres(const std::filesystem::path &stickRoot)
{
    CountedGenres out;
    const BaselineMoreReading reading = readRekordboxBaselineMore(stickRoot);
    if (reading.companionOtherVersion) {
        out.state = CountedGenres::State::OtherVersion;
        out.error = reading.error;
    } else if (reading.companionUnreadable) {
        out.state = CountedGenres::State::Unreadable;
        out.error = reading.error;
    } else if (reading.companion == BaselineMoreReading::File::Read
               && reading.record == BaselineMoreReading::File::Damaged) {
        // The record could not be read or was refused: whether the g lines
        // are bound to it cannot be told, and carried as none every genre
        // would be gone after one bad read of the record.
        out.state = CountedGenres::State::Unreadable;
        out.error = reading.error.empty() ? std::string("the record could not be read") : reading.error;
    } else {
        out.byTrack = recordedGenres(reading).byTrack;
    }
    return out;
}

std::map<GenreTrack, std::string> genresToRecord(const std::vector<GenreTrack> &recordTracks,
                                                 const std::map<GenreTrack, std::string> &counted,
                                                 const GenresAfterCommit &after)
{
    std::set<std::string> agreedKeys;
    for (const auto &[track, genre] : after.agreed) {
        agreedKeys.insert(track.first);
    }
    // What was counted, by exact path alone (#474): a genre is one exact
    // path's, whichever key it was counted under, the plain one or a twin's
    // own, which the file loses again once its partner is gone. A path
    // counted with two genres counts for none.
    std::map<std::string, std::string> countedByPath;
    std::set<std::string> countedTwice;
    for (const auto &[track, genre] : counted) {
        if (track.second.empty() || countedTwice.count(track.second) != 0) {
            continue;
        }
        if (const auto [at, first] = countedByPath.emplace(track.second, genre); !first && at->second != genre) {
            countedByPath.erase(at);
            countedTwice.insert(track.second);
        }
    }
    std::map<GenreTrack, std::string> out;
    for (const GenreTrack &track : recordTracks) {
        // `after` speaks of the plain key, which every track of the stick
        // has; the record holds each of two files that share it under a key
        // of its own (#474), and an older companion counted it under the
        // plain one. So each track is also asked by the plain key of its
        // exact path, which is that file's alone.
        const GenreTrack plain{track.second.empty() ? track.first : application::normalizedPathKey(track.second),
                               track.second};
        const auto either = [&](const std::map<GenreTrack, std::string> &genres) {
            const auto at = genres.find(track);
            return at != genres.end() ? at : genres.find(plain);
        };
        const auto known = [&](const std::set<std::string> &keys) {
            return keys.count(track.first) != 0 || keys.count(plain.first) != 0;
        };
        if (after.apartKeys.count(plain.first) != 0 && after.unknownKeys.count(plain.first) == 0) {
            // One of files the stick tells apart (#474): by its exact path
            // alone, so its twin agreed or unknown says nothing of it.
            if (const auto now = after.agreed.find(plain); now != after.agreed.end()) {
                out[track] = now->second;
            } else if (after.forgetAll || after.apartPaths.count(track.second) == 0
                       || after.unknownPaths.count(track.second) != 0) {
                continue;  // forgotten, as below
            } else if (const auto before = countedByPath.find(track.second); before != countedByPath.end()) {
                out[track] = before->second;
            }
            continue;
        }
        if (const auto now = either(after.agreed); now != after.agreed.end()) {
            out[track] = now->second;
        } else if (after.forgetAll || known(agreedKeys) || known(after.unknownKeys)) {
            continue;  // forgotten: what was counted before may no longer hold
        } else if (const auto before = countedByPath.find(track.second); before != countedByPath.end()) {
            out[track] = before->second;
        } else if (const auto pathless = counted.find(track); track.second.empty() && pathless != counted.end()) {
            out[track] = pathless->second;
        }
    }
    return out;
}

bool rewriteRecordedGenres(const std::filesystem::path &stickRoot, const CountedGenres &counted,
                           const GenresAfterCommit &after, const std::function<void(const std::string &)> &beforeWrite,
                           std::string *error, std::string *note, const TagsAfterCommit *tags)
{
    if (error == nullptr) {
        throw std::invalid_argument("rewriteRecordedGenres: the error out-parameter is required");
    }
    error->clear();
    if (note != nullptr) {
        note->clear();
    }
    try {
        if (counted.state == CountedGenres::State::OtherVersion) {
            if (note != nullptr) {
                *note = "the companion is of a newer version, left as it is (" + counted.error + ")";
            }
            return true;
        }
        if (counted.state == CountedGenres::State::Unreadable) {
            *error = "the companion could not be read before the record was written (" + counted.error + ")";
            return false;
        }
        std::string hash;
        std::string problem;
        const std::optional<domain::RekordboxBaseline> record =
            readRekordboxBaselineAndHash(stickRoot, &hash, &problem);
        if (!record) {
            if (problem.empty() && counted.byTrack.empty() && after.agreed.empty() && tags == nullptr) {
                return true;  // no record, nothing to record
            }
            *error = problem.empty() ? std::string("there is no record to bind the genres to") : problem;
            return false;
        }
        std::vector<GenreTrack> tracks;
        tracks.reserve(record->tracks.size());
        for (const domain::BaselineTrack &track : record->tracks) {
            tracks.emplace_back(track.pathKey, track.stickRelativePath);
        }
        const std::map<GenreTrack, std::string> genres = genresToRecord(tracks, counted.byTrack, after);
        if (genres.empty() && tags == nullptr) {
            // The error_code overload sets `ec` for a file that is not there
            // too: the type says it.
            std::error_code ec;
            if (fs::symlink_status(paths::stickRekordboxBaselineMore(stickRoot), ec).type()
                == fs::file_type::not_found) {
                return true;  // nothing to record and no companion to rebind
            }
        }
        std::vector<BaselineMoreKind> kinds;
        kinds.push_back({std::string(GenreKind), genreLines(genres)});
        // The tags' lines are free, so the new record did not touch them.
        const BaselineMoreReading there = readRekordboxBaselineMore(stickRoot, hash, std::string());
        if (there.companionUnreadable) {
            // Taken for a file without them, all that is carried would go.
            *error = "the companion could not be read (" + there.error + ")";
            return false;
        }
        if (tags != nullptr) {
            for (BaselineMoreKind &kind : tagKinds(tracks, there, *tags)) {
                kinds.push_back(std::move(kind));
            }
        } else {
            std::set<std::string> listed;
            for (const GenreTrack &track : tracks) {
                listed.insert(track.second);
            }
            if (auto left = tagLinesOf(there, [&](const std::string &path) { return listed.contains(path); })) {
                kinds.push_back(std::move(*left));
            }
        }
        return writeRekordboxBaselineMoreKinds(stickRoot, kinds, beforeWrite, error);
    } catch (const std::exception &e) {
        // The backup hook (a stick full or pulled) or anything below: the
        // save has landed, and this says the genres were not recorded.
        *error = e.what();
        return false;
    }
}

}  // namespace seabass::infrastructure::local
