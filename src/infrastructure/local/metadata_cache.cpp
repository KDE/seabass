// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/metadata_cache.hpp"

#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/file_times.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iterator>
#include <filesystem>
#include <system_error>
#include <fstream>
#include <locale>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "domain/mp3_lead_in.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/flat_json.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/shared_read_stream.hpp"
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

// See DurationCache's own toText(): ostringstream with an explicit
// classic locale, so a machine whose locale uses a comma decimal
// separator still writes "266.376000" and can read it back.
std::string toText(double value)
{
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.precision(6);
    oss << std::fixed << value;
    return oss.str();
}

std::string toText(long long value)
{
    return std::to_string(value);
}

// Deliberately NOT std::stod, for the locale reason spelled out in
// DurationCache's own parseDouble().
std::optional<double> parseDouble(const std::string &text)
{
    std::istringstream iss(text);
    iss.imbue(std::locale::classic());
    double value = 0.0;
    iss >> value;
    if (iss.fail() || !iss.eof()) {
        return std::nullopt;
    }
    return value;
}

std::optional<long long> parseLongLong(const std::string &text)
{
    long long value = 0;
    auto *begin = text.data();
    auto *end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

// A file written less than this ago may be written once more within the
// same step of its time (2 s on FAT, a second as it is kept here).
constexpr long long SettledSeconds = 4;

MetadataCache::FileStat statFile(const std::string &utf8Path)
{
    MetadataCache::FileStat out;
    // As DurationCache's own statFile(): on Windows a std::string path is
    // read in the ANSI code page, and bytes that are not UTF-8 throw,
    // which reads as "no such file".
    std::filesystem::path path;
    try {
        path = pathFromUtf8(utf8Path);
    } catch (const std::exception &) {
        return out;
    }
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return out;
    }
    auto mtime = seabass::infrastructure::lastWriteTime(path, ec);
    if (ec) {
        return out;
    }
    out.sizeBytes = static_cast<long long>(size);
    // As Unix time, floored: each standard library counts file times from
    // an epoch of its own (2174 with libstdc++, on Linux as well as MinGW,
    // 1601 with MSVC, 1970 only with libc++ on macOS) and a stick goes
    // between machines, so the raw count is not portable. floor rather
    // than duration_cast, so a time before 1970 rounds down to its own
    // second on every platform too.
    out.mtimeSeconds = static_cast<long long>(
        std::chrono::floor<std::chrono::seconds>(toSystemClock(mtime)).time_since_epoch().count());
    out.ok = true;
    return out;
}

// The value of "nolength" for the file as it is now: what searched it and a
// SHA-256 of its first, middle and last 4 KB, or of all of a file below
// 12 KB. For an MP3: TagLib found no frame anywhere in the damaged one, and
// the whole one has some in the middle. Other formats say their length in
// one place, an M4A in an index that may be at its end and larger than
// 4 KB, so there the damage can lie between the three. Empty when a piece
// did not come whole.
std::string noLengthText(const std::string &utf8Path, long long sizeBytes, const std::string &readBy)
{
    constexpr long long Piece = 4096;
    std::vector<std::pair<long long, long long>> pieces{{0, sizeBytes}};
    if (sizeBytes >= 3 * Piece) {
        pieces = {{0, Piece}, {(sizeBytes - Piece) / 2, Piece}, {sizeBytes - Piece, Piece}};
    }
    try {
        SharedReadStream in(longPathSafe(pathFromUtf8(utf8Path)));
        if (!in) {
            return {};
        }
        hashing::Sha256 sha;
        for (const auto &[at, size] : pieces) {
            std::string bytes(static_cast<std::size_t>(size), '\0');
            in.seekg(static_cast<std::streamoff>(at));
            if (!in || (size > 0 && !in.read(bytes.data(), static_cast<std::streamsize>(size)))) {
                return {};
            }
            sha.update(std::string_view(bytes));
        }
        return readBy + " " + hashing::toHex(sha.finish());
    } catch (const std::exception &) {
        return {};
    }
}

// Missing string fields are absent metadata, not a corrupt line: a file
// with no artist tag is completely ordinary, and dropping its entry
// would mean re-reading that file on every single scan forever.
std::string fieldOrEmpty(const std::map<std::string, std::string> &fields, const char *key)
{
    auto it = fields.find(key);
    return it == fields.end() ? std::string() : it->second;
}

long long intFieldOrZero(const std::map<std::string, std::string> &fields, const char *key)
{
    auto it = fields.find(key);
    if (it == fields.end()) {
        return 0;
    }
    auto parsed = parseLongLong(it->second);
    return parsed ? *parsed : 0;
}

// The "mp3leadin" field (#50): absent when the entry was written before
// the probe read lead-ins (or for a file that is not an MP3), "-" when
// the probe looked and found none it could read, otherwise the version
// of the parser that read it (audio::Mp3LeadInParserVersion) and the
// eleven fields of domain::Mp3LeadIn separated by spaces:
//   "<version> <info> <tag N|L|S|C|O> <crcValid> <delay> <padding> <modeMatches> <vbri> <rate> <samplesPerFrame>
//    <tagFrameFirst> <tagFrameHasCounts>"
// A value this build cannot parse, or one another parser version wrote,
// reads as absent, so the file is probed again rather than taken to have
// no lead-in, or the lead-in an older parser got wrong.
constexpr const char *LeadInNone = "-";

std::string leadInText(const std::optional<domain::Mp3LeadIn> &leadIn)
{
    if (!leadIn) {
        return LeadInNone;
    }
    const char tag = leadIn->tag == domain::Mp3LeadIn::Tag::Lame   ? 'L'
                     : leadIn->tag == domain::Mp3LeadIn::Tag::LameL3 ? 'S'
                     : leadIn->tag == domain::Mp3LeadIn::Tag::Lavc ? 'C'
                     : leadIn->tag == domain::Mp3LeadIn::Tag::Other ? 'O'
                                                                    : 'N';
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << audio::Mp3LeadInParserVersion << ' ' << int(leadIn->infoFrame) << ' ' << tag << ' ' << int(leadIn->lameCrcValid) << ' '
        << leadIn->encoderDelay << ' ' << leadIn->encoderPadding << ' ' << int(leadIn->infoFrameModeMatchesAudio)
        << ' ' << int(leadIn->vbri) << ' ' << leadIn->sampleRate << ' ' << leadIn->samplesPerFrame << ' '
        << int(leadIn->tagFrameFirst) << ' ' << int(leadIn->tagFrameHasCounts);
    return out.str();
}

// True when `text` is a lead-in this build reads, with `out` filled.
bool parseLeadIn(const std::string &text, application::FileMetadata &out)
{
    if (text == LeadInNone) {
        out.mp3LeadInRead = true;
        out.mp3LeadIn.reset();
        return true;
    }
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    int version = 0;
    int info = 0;
    char tag = 0;
    int crc = 0;
    int modes = 0;
    int vbri = 0;
    int first = 0;
    int counts = 0;
    domain::Mp3LeadIn leadIn;
    if (!(in >> version >> info >> tag >> crc >> leadIn.encoderDelay >> leadIn.encoderPadding >> modes >> vbri
          >> leadIn.sampleRate >> leadIn.samplesPerFrame >> first >> counts)
        || version != audio::Mp3LeadInParserVersion) {
        return false;
    }
    // Numbers no MP3 can have: a damaged or hand-edited line, read again
    // rather than trusted. The delay and padding are 12-bit fields, the
    // rate one of MPEG's nine, a Layer III frame 576 or 1152 samples.
    constexpr int MpegRates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
    const auto inField = [](int value) { return value >= 0 && value <= 4095; };
    if (!inField(leadIn.encoderDelay) || !inField(leadIn.encoderPadding)
        || std::find(std::begin(MpegRates), std::end(MpegRates), leadIn.sampleRate) == std::end(MpegRates)
        || (leadIn.samplesPerFrame != 576 && leadIn.samplesPerFrame != 1152)) {
        return false;
    }
    switch (tag) {
    case 'N':
        leadIn.tag = domain::Mp3LeadIn::Tag::None;
        break;
    case 'L':
        leadIn.tag = domain::Mp3LeadIn::Tag::Lame;
        break;
    case 'S':
        leadIn.tag = domain::Mp3LeadIn::Tag::LameL3;
        break;
    case 'C':
        leadIn.tag = domain::Mp3LeadIn::Tag::Lavc;
        break;
    case 'O':
        leadIn.tag = domain::Mp3LeadIn::Tag::Other;
        break;
    default:
        return false;
    }
    leadIn.infoFrame = info != 0;
    leadIn.lameCrcValid = crc != 0;
    leadIn.infoFrameModeMatchesAudio = modes != 0;
    leadIn.vbri = vbri != 0;
    leadIn.tagFrameFirst = first != 0;
    leadIn.tagFrameHasCounts = counts != 0;
    out.mp3LeadInRead = true;
    out.mp3LeadIn = leadIn;
    return true;
}

}  // namespace

// The root in normalStickRoot()'s spelling first: relativeKey() compares
// it by prefix with the readers' normalized track paths, and a root such
// as "/media//x/STICK" or "STICK/." missed every one of them (#90).
MetadataCache::MetadataCache(std::string stickRoot)
    : m_stickRoot(normalizeSeparators(paths::normalStickRoot(stickRoot)))
{
    // The cache path from the root as normalStickRoot() gives it, BEFORE
    // the separator is stripped, as CachedAudioContentProbe does: a stick
    // at a drive root is "D:/" there, and stripped it is "D:", which joins
    // to the drive-relative "D:Seabass/..." on Windows; "/" would become
    // "" and put the cache in the working directory.
    m_cachePath = paths::stickMetadataCache(pathFromUtf8(m_stickRoot));
    // Stripped only for relativeKey()'s prefix arithmetic.
    while (!m_stickRoot.empty() && m_stickRoot.back() == '/') {
        m_stickRoot.pop_back();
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
        auto fields = parseFlatObject(line);
        if (!fields) {
            continue;  // a torn or hand-edited line costs one entry, not the cache
        }
        auto path = fields->find("path");
        auto duration = fields->find("duration");
        auto size = fields->find("size");
        auto mtime = fields->find("mtime");
        if (path == fields->end() || duration == fields->end() || size == fields->end() ||
            mtime == fields->end()) {
            continue;
        }
        auto parsedDuration = parseDouble(duration->second);
        auto parsedSize = parseLongLong(size->second);
        auto parsedMtime = parseLongLong(mtime->second);
        if (!parsedDuration || !parsedSize || !parsedMtime || *parsedDuration < 0.0) {
            continue;
        }

        application::FileMetadata metadata;
        metadata.title = fieldOrEmpty(*fields, "title");
        metadata.artist = fieldOrEmpty(*fields, "artist");
        metadata.album = fieldOrEmpty(*fields, "album");
        metadata.durationSeconds = *parsedDuration;
        metadata.bitrate = static_cast<int>(intFieldOrZero(*fields, "bitrate"));
        metadata.sampleRate = static_cast<int>(intFieldOrZero(*fields, "samplerate"));
        // Absent reads as "estimated", not as "exact". An entry written
        // by some future version that dropped the field, or a
        // hand-edited line, must not be able to promote a guess into a
        // fact that a caller will then delete a file over.
        auto estimated = fields->find("estimated");
        metadata.durationIsEstimated = estimated == fields->end() || estimated->second != "0";
        if (auto leadIn = fields->find("mp3leadin"); leadIn != fields->end()) {
            parseLeadIn(leadIn->second, metadata);
        }
        const auto none = fields->find("nolength");
        const std::string noLength = *parsedDuration == 0.0 && none != fields->end() ? none->second : std::string();
        // No duration is only good for an entry that holds a lead-in, or
        // says that there is none.
        if (*parsedDuration == 0.0 && !metadata.mp3LeadInRead && noLength.empty()) {
            continue;
        }

        m_entries[normalizeSeparators(path->second)] = Entry{std::move(metadata), *parsedSize, *parsedMtime, noLength};
    }
}

std::string MetadataCache::relativeKey(const std::string &absoluteFilePath) const
{
    std::string path = normalizeSeparators(absoluteFilePath);
    if (m_stickRoot.empty() || path.size() <= m_stickRoot.size() + 1) {
        return {};
    }
    if (path.compare(0, m_stickRoot.size(), m_stickRoot) != 0 || path[m_stickRoot.size()] != '/') {
        return {};
    }
    return path.substr(m_stickRoot.size() + 1);
}

std::optional<application::FileMetadata> MetadataCache::lookupLeadIn(const std::string &absoluteFilePath,
                                                                     bool checkFile) const
{
    const std::string key = relativeKey(absoluteFilePath);
    if (key.empty()) {
        return std::nullopt;
    }
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        return std::nullopt;
    }
    if (checkFile) {
        const FileStat current = statFile(absoluteFilePath);
        if (!current.ok || current.sizeBytes != it->second.sizeBytes ||
            current.mtimeSeconds != it->second.mtimeSeconds) {
            return std::nullopt;  // changed (or gone) since it was read
        }
    }
    return it->second.metadata;
}

std::optional<application::FileMetadata> MetadataCache::lookupByPathOnly(const std::string &absoluteFilePath) const
{
    auto found = lookupLeadIn(absoluteFilePath, false);
    if (found && found->durationSeconds <= 0.0) {
        return std::nullopt;  // a lead-in alone, or no length at all
    }
    return found;
}

std::optional<application::FileMetadata> MetadataCache::lookup(const std::string &absoluteFilePath) const
{
    auto found = lookupLeadIn(absoluteFilePath, true);
    if (found && found->durationSeconds <= 0.0) {
        return std::nullopt;  // a lead-in alone, or no length at all
    }
    return found;
}

void MetadataCache::store(const std::string &absoluteFilePath, const application::FileMetadata &metadata)
{
    if (metadata.durationSeconds <= 0.0 && !metadata.mp3LeadInRead) {
        return;
    }
    const std::string key = relativeKey(absoluteFilePath);
    if (key.empty()) {
        return;
    }
    const FileStat current = statFile(absoluteFilePath);
    if (!current.ok) {
        return;
    }
    // A lead-in alone leaves it known that the unchanged file has no length.
    const auto had = m_entries.find(key);
    std::string noLength;
    if (metadata.durationSeconds <= 0.0 && had != m_entries.end() && had->second.sizeBytes == current.sizeBytes
        && had->second.mtimeSeconds == current.mtimeSeconds) {
        noLength = had->second.noLength;
    }
    m_entries[key] = Entry{metadata, current.sizeBytes, current.mtimeSeconds, std::move(noLength)};
    m_dirty = true;
}

MetadataCache::FileStat MetadataCache::statOf(const std::string &absoluteFilePath)
{
    return statFile(absoluteFilePath);
}

bool MetadataCache::knownNoLength(const std::string &absoluteFilePath, const std::string &readBy) const
{
    const auto it = m_entries.find(relativeKey(absoluteFilePath));
    if (it == m_entries.end() || readBy.empty() || it->second.noLength.rfind(readBy + " ", 0) != 0) {
        return false;
    }
    const FileStat current = statFile(absoluteFilePath);
    return current.ok && current.sizeBytes == it->second.sizeBytes && current.mtimeSeconds == it->second.mtimeSeconds
        && noLengthText(absoluteFilePath, current.sizeBytes, readBy) == it->second.noLength;
}

void MetadataCache::storeNoLength(const std::string &absoluteFilePath, const std::string &readBy, const FileStat &before)
{
    const std::string key = relativeKey(absoluteFilePath);
    // An MP3 only: see noLengthText().
    if (key.empty() || readBy.empty() || !before.ok || !domain::hasMp3Extension(absoluteFilePath)) {
        return;
    }
    // Read before the file is looked at again, which vouches for it too.
    std::string noLength = noLengthText(absoluteFilePath, before.sizeBytes, readBy);
    const FileStat current = statFile(absoluteFilePath);
    if (noLength.empty() || current != before) {
        return;
    }
    const long long now =
        std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()).time_since_epoch().count();
    if (now - current.mtimeSeconds < SettledSeconds) {
        return;
    }
    Entry entry{{}, current.sizeBytes, current.mtimeSeconds, noLength};
    if (const auto had = m_entries.find(key); had != m_entries.end() && had->second.sizeBytes == current.sizeBytes
        && had->second.mtimeSeconds == current.mtimeSeconds) {
        if (had->second.noLength == noLength || had->second.metadata.durationSeconds > 0.0) {
            return;  // known, or it had a length once: that one stays
        }
        entry.metadata = had->second.metadata;
    }
    m_entries[key] = std::move(entry);
    m_dirty = true;
}

bool MetadataCache::save()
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
    std::string out;
    for (const auto &[key, entry] : m_entries) {
        std::map<std::string, std::string> fields{{"path", key},
                                {"title", entry.metadata.title},
                                {"artist", entry.metadata.artist},
                                {"album", entry.metadata.album},
                                {"duration", toText(entry.metadata.durationSeconds)},
                                {"estimated", entry.metadata.durationIsEstimated ? "1" : "0"},
                                {"bitrate", toText(static_cast<long long>(entry.metadata.bitrate))},
                                {"samplerate", toText(static_cast<long long>(entry.metadata.sampleRate))},
                                {"size", toText(entry.sizeBytes)},
                                {"mtime", toText(entry.mtimeSeconds)}};
        if (entry.metadata.mp3LeadInRead) {
            fields["mp3leadin"] = leadInText(entry.metadata.mp3LeadIn);
        }
        if (!entry.noLength.empty()) {
            fields["nolength"] = entry.noLength;
        }
        out += writeFlatObject(fields);
        out += "\n";
    }
    // The cache lives in <stick>/Seabass/caches now, which may not exist
    // yet: writeFileDurablyAtomic() writes to the path it is given and
    // does not create parents, so without this every save fails silently
    // on a stick Seabass has not written to before.
    std::error_code dirEc;
    std::filesystem::create_directories(m_cachePath.parent_path(), dirEc);
    if (!writeFileDurablyAtomic(pathToUtf8(m_cachePath), out, WhenOpen::Fail)) {
        return false;
    }
    m_dirty = false;
    return true;
}

}  // namespace seabass::infrastructure::local
