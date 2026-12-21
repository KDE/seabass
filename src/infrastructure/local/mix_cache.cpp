// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/mix_cache.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <exception>
#include <fstream>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/flat_json.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace
{

std::string normalizeSeparators(std::string path)
{
    for (auto &c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
    return path;
}

// Fixed to `decimals`, then without trailing zeros: a groove holds many
// small numbers and zeros, and this keeps a line near 2 kB rather than 4.
std::string toText(double value, int decimals)
{
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.precision(decimals);
    oss << std::fixed << value;
    std::string text = oss.str();
    if (text.find('.') != std::string::npos) {
        while (text.back() == '0') {
            text.pop_back();
        }
        if (text.back() == '.') {
            text.pop_back();
        }
    }
    if (text == "-0") {
        text = "0";
    }
    return text;
}

// The bounds a value read back must keep, with room around what the
// measure gives (musicanalyze/experimental/mix.hpp): a lag, spread or onset within the
// 80 ms a body is looked for in, an offset within the 65 ms a grid is
// taken off, a low end within its 150 ms, a beat of 12 BPM or faster.
constexpr double MostLagMs = 100.0;
constexpr double MostOffsetMs = 100.0;
constexpr double MostLowEndMs = 200.0;
constexpr double MostBeatMs = 5000.0;
// How each refusal is spelled in the file: the words the measures gave
// before they had an AnalysisError, so a line written then reads back as
// the same refusal. Read back through this table, written through
// storedWord() below, and a static_assert keeps the two the same. Not musicanalyze::errorString(), which is for a log
// and may be reworded; these are the file's own and stay as they are.
constexpr std::pair<musicanalyze::AnalysisError, const char *> StoredErrors[] = {
    {musicanalyze::AnalysisError::TooShort, "too short"},
    {musicanalyze::AnalysisError::TooLong, "too long"},
    {musicanalyze::AnalysisError::SampleRateUnsupported, "unsupported sample rate"},
    {musicanalyze::AnalysisError::GridNotUsable, "grid not usable"},
    {musicanalyze::AnalysisError::NoBeatFound, "no beat found"},
    {musicanalyze::AnalysisError::GridDoesNotFit, "grid does not fit"},
    {musicanalyze::AnalysisError::AlreadyFinished, "finished"},
    {musicanalyze::AnalysisError::NoSampleRate, "no sample rate"},
    {musicanalyze::AnalysisError::SampleRateTooLow, "sample rate too low"},
    {musicanalyze::AnalysisError::NoSamples, "no samples"},
};

// The file's word for an error: empty for none. A switch with no default,
// so a new AnalysisError does not build here until it has a word of its
// own (an error, not a warning, since the project builds without -Wall).
// The library may add errors at the end (lib/musicanalyze/docs/
// binary-compatibility.md), and Seabass builds it in the same tree, so the
// build error is the wanted answer: a new error must not be written as
// empty, which reads back as measured. A value no case knows (only a cast
// could make one) gets a word the table does not hold, so it reads back as
// not trusted rather than as measured.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#endif
constexpr std::string_view storedWord(musicanalyze::AnalysisError error)
{
    switch (error) {
    case musicanalyze::AnalysisError::None:
        return {};
    case musicanalyze::AnalysisError::NoSampleRate:
        return "no sample rate";
    case musicanalyze::AnalysisError::SampleRateTooLow:
        return "sample rate too low";
    case musicanalyze::AnalysisError::SampleRateUnsupported:
        return "unsupported sample rate";
    case musicanalyze::AnalysisError::NoSamples:
        return "no samples";
    case musicanalyze::AnalysisError::TooShort:
        return "too short";
    case musicanalyze::AnalysisError::TooLong:
        return "too long";
    case musicanalyze::AnalysisError::GridNotUsable:
        return "grid not usable";
    case musicanalyze::AnalysisError::NoBeatFound:
        return "no beat found";
    case musicanalyze::AnalysisError::GridDoesNotFit:
        return "grid does not fit";
    case musicanalyze::AnalysisError::AlreadyFinished:
        return "finished";
    // No word: store() keeps no cancelled measurement, so none is ever
    // written, and a line that says "cancelled" is not trusted.
    case musicanalyze::AnalysisError::Cancelled:
        return {};
    }
    return "unknown error";
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

// The table that reads a word back says what the switch writes.
static_assert(
    [] {
        for (const auto &[known, spelled] : StoredErrors) {
            if (storedWord(known) != spelled) {
                return false;
            }
        }
        return true;
    }(),
    "StoredErrors and storedWord() spell an error differently");

std::string storedError(musicanalyze::AnalysisError error)
{
    return std::string(storedWord(error));
}

// The error a stored word stands for: None for an empty one, nothing for a
// word the cache does not know (a line from a later Seabass, or edited by
// hand), which is then not trusted rather than read as measured.
std::optional<musicanalyze::AnalysisError> errorStored(const std::string &spelled)
{
    if (spelled.empty()) {
        return musicanalyze::AnalysisError::None;
    }
    for (const auto &[known, word] : StoredErrors) {
        if (spelled == word) {
            return known;
        }
    }
    return std::nullopt;
}

// Not std::stod: that follows the global C locale, which Qt sets from
// the environment, and a comma locale would stop at the '.'.
std::optional<double> parseDouble(const std::string &text)
{
    std::istringstream iss(text);
    iss.imbue(std::locale::classic());
    double value = 0.0;
    iss >> value;
    if (iss.fail() || !iss.eof() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

std::optional<long long> parseLongLong(const std::string &text)
{
    long long value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

struct FileStat
{
    long long sizeBytes = 0;
    long long mtimeSeconds = 0;
    bool ok = false;
};

FileStat statFile(const std::string &utf8Path)
{
    FileStat out;
    std::filesystem::path path;
    try {
        path = pathFromUtf8(utf8Path);
    } catch (const std::exception &) {
        return out;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return out;
    }
    const auto mtime = seabass::infrastructure::lastWriteTime(path, ec);
    if (ec) {
        return out;
    }
    out.sizeBytes = static_cast<long long>(size);
    // As Unix time: each standard library counts file times from an epoch
    // of its own, and a stick goes between machines.
    out.mtimeSeconds = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::seconds>(toSystemClock(mtime).time_since_epoch()).count());
    out.ok = true;
    return out;
}

std::optional<musicanalyze::experimental::MixMeasures> measuresFrom(const std::map<std::string, std::string> &fields)
{
    const auto text = [&fields](const char *key) -> std::optional<std::string> {
        const auto found = fields.find(key);
        return found == fields.end() ? std::nullopt : std::optional<std::string>(found->second);
    };
    musicanalyze::experimental::MixMeasures m;
    const auto revision = text("revision");
    const auto parsedRevision = revision ? parseLongLong(*revision) : std::nullopt;
    if (!parsedRevision) {
        return std::nullopt;
    }
    m.revision = static_cast<int>(*parsedRevision);
    const auto error = errorStored(text("error").value_or(""));
    if (!error) {
        return std::nullopt;
    }
    m.error = *error;
    // The grid's on-beat ratio, kept on a grid refused as not fitting too
    // (and on no other refusal): a ratio of rises, above 0 and of any size
    // (audio with nothing near the half beats reads as high as a float
    // holds).
    if ((m.isValid() || m.error == musicanalyze::AnalysisError::GridDoesNotFit) && text("onbeat") && !text("onbeat")->empty()) {
        const auto ratio = parseDouble(*text("onbeat"));
        if (!ratio || !(*ratio > 0.0)) {
            return std::nullopt;
        }
        m.gridOnBeatRatio = ratio;
    }
    if (!m.isValid()) {
        return m;
    }
    // Each value within what a measure can give, with room: one outside
    // (a hand-edited or damaged line) makes the entry untrusted, so the
    // file is listened to again.
    const auto number = [&](const char *key, double lowest, double highest) -> std::optional<double> {
        const auto value = text(key) ? parseDouble(*text(key)) : std::nullopt;
        return value && *value >= lowest && *value <= highest ? value : std::nullopt;
    };
    const auto lagOrNone = [&](const char *key, std::optional<double> &into) {
        if (text(key) && !text(key)->empty()) {
            into = number(key, 0.0, MostLagMs);
            return into.has_value();
        }
        return true;
    };
    const auto withoutBody = number("nobody", 0.0, 1.0);
    const auto offset = number("offset", -MostOffsetMs, MostOffsetMs);
    const auto beat = number("beat", 0.0, MostBeatMs);
    const auto steady = text("steady");
    const auto bar = text("bar");
    const auto groove = text("groove");
    // A beat of no length is none: 12 BPM (5000 ms) or faster, and some.
    if (!withoutBody || !offset || !beat || !(*beat > 0.0) || !steady || !bar || !groove) {
        return std::nullopt;
    }
    m.kickWithoutBodyShare = *withoutBody;
    m.beatIntervalMs = *beat;
    // Where the kick's rises in the lowest band end, where measured.
    if (text("lowend") && !text("lowend")->empty()) {
        m.kickLowEndMs = number("lowend", 0.0, MostLowEndMs);
        if (!m.kickLowEndMs) {
            return std::nullopt;
        }
    }
    // Where the kick's body is halfway up: kept, not used yet.
    if (!lagOrNone("onset", m.kickOnsetMs)) {
        return std::nullopt;
    }
    m.gridOffsetMs = *offset;
    m.isKickSteady = *steady == "1";
    m.hasDownbeat = *bar == "1";
    if (text("lag") && !text("lag")->empty()) {
        m.kickLagMs = number("lag", 0.0, MostLagMs);
        m.kickSpreadMs = number("spread", 0.0, MostLagMs);
        if (!m.kickLagMs || !m.kickSpreadMs) {
            return std::nullopt;
        }
    }
    if (m.isKickSteady && !m.kickLagMs) {
        return std::nullopt;
    }
    std::istringstream values(*groove);
    values.imbue(std::locale::classic());
    // All zeros is no groove, as the measure gives none where no band rose.
    musicanalyze::experimental::GrooveProfile profile{};
    bool anyRise = false;
    for (std::size_t band = 0; band < musicanalyze::experimental::GrooveBands; ++band) {
        for (std::size_t step = 0; step < musicanalyze::experimental::GrooveSteps; ++step) {
            double value = 0.0;
            if (!(values >> value) || !std::isfinite(value)) {
                return std::nullopt;
            }
            // A share of a band's rises: a hand-edited or damaged value
            // outside 0 to 1 is brought back into it.
            value = std::clamp(value, 0.0, 1.0);
            profile[band][step] = static_cast<float>(value);
            anyRise = anyRise || value > 0.0;
        }
    }
    if (anyRise) {
        m.groove = profile;
    }
    std::string rest;
    if (values >> rest) {
        return std::nullopt;
    }
    return m;
}

std::vector<std::string> components(const std::string &path)
{
    std::vector<std::string> parts;
    std::string part;
    for (const char c : path) {
        if (c == '/') {
            if (!part.empty()) {
                parts.push_back(std::move(part));
                part.clear();
            }
        } else {
            part += c;
        }
    }
    if (!part.empty()) {
        parts.push_back(std::move(part));
    }
    return parts;
}

// Larger than any cache of a real stick (2 kB a track): a file past it
// is not this cache, and is not read.
constexpr std::uintmax_t LargestReadBytes = 64ull * 1024 * 1024;

}  // namespace

// The root spelled as normalStickRoot() gives it, for the cache's path,
// then without its last separator for relativeKey()'s prefix
// arithmetic, as DurationCache does.
MixCache::MixCache(std::string stickRoot) : m_stickRoot(normalizeSeparators(paths::normalStickRoot(stickRoot)))
{
    m_cachePath = paths::stickMixCache(pathFromUtf8(m_stickRoot));
    while (!m_stickRoot.empty() && m_stickRoot.back() == '/') {
        m_stickRoot.pop_back();
    }
    std::error_code sizeEc;
    const std::uintmax_t bytes = std::filesystem::file_size(m_cachePath, sizeEc);
    if (sizeEc || bytes > LargestReadBytes) {
        return;
    }
    std::ifstream in(m_cachePath, std::ios::binary);
    if (!in) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        const auto fields = parseFlatObject(line);
        if (!fields) {
            continue;  // a torn or hand-edited line costs one entry, not the cache
        }
        const auto path = fields->find("path");
        const auto size = fields->find("size");
        const auto mtime = fields->find("mtime");
        if (path == fields->end() || size == fields->end() || mtime == fields->end()) {
            continue;
        }
        const auto parsedSize = parseLongLong(size->second);
        const auto parsedMtime = parseLongLong(mtime->second);
        auto measures = measuresFrom(*fields);
        // Measured by other code: the next save leaves it out.
        if (!parsedSize || !parsedMtime || !measures || measures->revision != musicanalyze::experimental::mixRevision()) {
            m_dirty = true;
            continue;
        }
        const std::string spelled = normalizeSeparators(path->second);
        m_entries[application::normalizedPathKey(spelled)] = Entry{std::move(*measures), *parsedSize, *parsedMtime, spelled};
    }
}

MixCache::Place MixCache::placeOf(const std::string &absoluteFilePath) const
{
    // Compared as path keys (application::normalizedPathKey): a drive
    // letter or a folder spelled in another case, or another Unicode form,
    // is the same place on the stick's filesystems.
    const std::string path = normalizeSeparators(absoluteFilePath);
    const std::string rootKey = application::normalizedPathKey(m_stickRoot);
    const std::string pathKey = application::normalizedPathKey(path);
    if (rootKey.empty() || pathKey.size() <= rootKey.size() + 1 || pathKey.compare(0, rootKey.size(), rootKey) != 0
        || pathKey[rootKey.size()] != '/') {
        return {};
    }
    // The path below the root as it is spelled, for finding the file again:
    // the components past the root's.
    const std::vector<std::string> rootParts = components(m_stickRoot);
    const std::vector<std::string> parts = components(path);
    if (parts.size() <= rootParts.size()) {
        return {};
    }
    std::string spelled;
    for (std::size_t i = rootParts.size(); i < parts.size(); ++i) {
        spelled += (spelled.empty() ? "" : "/") + parts[i];
    }
    return Place{application::normalizedPathKey(spelled), spelled};
}

std::optional<musicanalyze::experimental::MixMeasures> MixCache::lookup(const std::string &absoluteFilePath) const
{
    const Place place = placeOf(absoluteFilePath);
    if (place.key.empty()) {
        return std::nullopt;
    }
    const auto found = m_entries.find(place.key);
    if (found == m_entries.end()) {
        return std::nullopt;
    }
    const FileStat current = statFile(absoluteFilePath);
    if (!current.ok || current.sizeBytes != found->second.sizeBytes
        || current.mtimeSeconds != found->second.mtimeSeconds) {
        return std::nullopt;
    }
    return found->second.measures;
}

std::optional<MixCache::Stamp> MixCache::stampOf(const std::string &absoluteFilePath)
{
    const FileStat current = statFile(absoluteFilePath);
    if (!current.ok) {
        return std::nullopt;
    }
    return Stamp{current.sizeBytes, current.mtimeSeconds};
}

void MixCache::store(const std::string &absoluteFilePath, const musicanalyze::experimental::MixMeasures &measures)
{
    if (const auto stamp = stampOf(absoluteFilePath)) {
        store(absoluteFilePath, measures, *stamp);
    }
}

void MixCache::store(const std::string &absoluteFilePath, const musicanalyze::experimental::MixMeasures &measures, const Stamp &stamp)
{
    // A cancelled measurement says nothing of the file: what was stored stays.
    if (measures.error == musicanalyze::AnalysisError::Cancelled) {
        return;
    }
    const Place place = placeOf(absoluteFilePath);
    if (place.key.empty()) {
        return;
    }
    m_entries[place.key] = Entry{measures, stamp.sizeBytes, stamp.mtimeSeconds, place.spelled};
    m_dirty = true;
}

std::string MixCache::lineFor(const std::string &relativePath, long long sizeBytes, long long mtimeSeconds,
                              const musicanalyze::experimental::MixMeasures &measures)
{
    std::map<std::string, std::string> fields{{"path", relativePath},
                                              {"size", std::to_string(sizeBytes)},
                                              {"mtime", std::to_string(mtimeSeconds)},
                                              {"revision", std::to_string(measures.revision)},
                                              {"error", storedError(measures.error)}};
    // The on-beat ratio where measured or refused as not fitting, to every
    // digit a double holds, so it reads back the same: one a hair under
    // MixOnBeatRatioBelow is not read back on it.
    if (measures.gridOnBeatRatio && (measures.isValid() || measures.error == musicanalyze::AnalysisError::GridDoesNotFit)) {
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        oss.precision(std::numeric_limits<double>::max_digits10);
        oss << *measures.gridOnBeatRatio;
        fields["onbeat"] = oss.str();
    }
    if (measures.isValid()) {
        fields["lag"] = measures.kickLagMs ? toText(*measures.kickLagMs, 3) : std::string();
        fields["spread"] = measures.kickSpreadMs ? toText(*measures.kickSpreadMs, 3) : std::string();
        fields["nobody"] = toText(measures.kickWithoutBodyShare, 4);
        fields["beat"] = toText(measures.beatIntervalMs, 3);
        fields["lowend"] = measures.kickLowEndMs ? toText(*measures.kickLowEndMs, 3) : std::string();
        fields["onset"] = measures.kickOnsetMs ? toText(*measures.kickOnsetMs, 3) : std::string();
        fields["steady"] = measures.isKickSteady ? "1" : "0";
        fields["offset"] = toText(measures.gridOffsetMs, 3);
        fields["bar"] = measures.hasDownbeat ? "1" : "0";
        std::string groove;
        // No groove is written as all zeros, as it always was.
        for (const auto &band : measures.groove.value_or(musicanalyze::experimental::GrooveProfile{})) {
            for (const float value : band) {
                if (!groove.empty()) {
                    groove += ' ';
                }
                groove += toText(value, 5);
            }
        }
        fields["groove"] = std::move(groove);
    }
    return writeFlatObject(fields);
}

bool MixCache::save()
{
    if (!m_dirty) {
        return true;
    }
    // Not while a backup or a restore has the stick (#402): the cache is
    // part of what it copies. Skipped and kept dirty: a save of this object
    // after the job writes it, and what an object gone by then measured is
    // measured again by the next pass. Nothing relies on it being kept.
    if (StickJobGate::instance().holds(m_cachePath)) {
        return true;
    }
    // Entries whose file is gone are dropped on the way out: otherwise the
    // file only grows with every rename and deletion. A stat that errors is
    // not a missing file (a stick pulled mid-save would empty the cache):
    // only a clean "no" drops a row.
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        std::error_code existsEc;
        const bool present = std::filesystem::exists(
            pathFromUtf8(m_stickRoot) / pathFromUtf8(it->second.spelled), existsEc);
        if (!existsEc && !present) {
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }
    std::string out;
    for (const auto &[key, entry] : m_entries) {
        out += lineFor(entry.spelled, entry.sizeBytes, entry.mtimeSeconds, entry.measures);
        out += "\n";
    }
    std::error_code dirEc;
    std::filesystem::create_directories(m_cachePath.parent_path(), dirEc);
    if (!writeFileDurablyAtomic(pathToUtf8(m_cachePath), out, WhenOpen::Fail)) {
        return false;
    }
    m_dirty = false;
    return true;
}

}  // namespace seabass::infrastructure::local
