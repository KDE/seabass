// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/playback_timeline.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <istream>
#include <stdexcept>
#include <streambuf>
#include <system_error>
#include <utility>

#include "domain/matching_policy.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::audio
{

namespace
{

// An archive entry as the seekable stream readMp3LeadIn() takes: every
// read goes to its own place in the entry, so the tags are jumped over.
class EntryBuffer : public std::streambuf
{
public:
    explicit EntryBuffer(local::BrowsedBackupEntry entry) : m_entry(std::move(entry)) {}

protected:
    std::streamsize xsgetn(char *into, std::streamsize size) override
    {
        const auto bytes = local::readBrowsedBackupFileRange(m_entry, m_at, static_cast<std::size_t>(size));
        if (!bytes) {
            throw std::runtime_error("the archive cannot be read");  // the stream's badbit
        }
        std::copy(bytes->begin(), bytes->end(), into);
        m_at += bytes->size();
        return static_cast<std::streamsize>(bytes->size());
    }
    pos_type seekpos(pos_type to, std::ios_base::openmode) override
    {
        m_at = static_cast<std::uint64_t>(std::streamoff(to));
        return to;
    }

private:
    local::BrowsedBackupEntry m_entry;
    std::uint64_t m_at = 0;
};

}  // namespace

std::optional<domain::Mp3LeadIn> leadInOfTrack(const std::string &filePath)
{
    const std::filesystem::path path = pathFromUtf8(filePath);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (auto entry = local::browsedBackupEntryFor(path)) {
            EntryBuffer buffer(std::move(*entry));
            std::istream in(&buffer);
            return readMp3LeadIn(in);
        }
    }
    return readMp3LeadIn(filePath);
}

namespace
{

std::uint32_t le32(const std::string &b, std::size_t at)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(b[at]))
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 1])) << 8)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 2])) << 16)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 3])) << 24);
}

std::uint32_t be32(const std::string &b, std::size_t at)
{
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at])) << 24)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 1])) << 16)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 2])) << 8)
        | static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + 3]));
}

// An AIFF COMM chunk's sample rate: IEEE 754 80-bit extended, big endian.
double extended80(const std::string &b, std::size_t at)
{
    const int exponent = ((static_cast<unsigned char>(b[at]) & 0x7F) << 8) | static_cast<unsigned char>(b[at + 1]);
    std::uint64_t mantissa = 0;
    for (std::size_t i = at + 2; i < at + 10; ++i) {
        mantissa = (mantissa << 8) | static_cast<unsigned char>(b[i]);
    }
    if (exponent == 0 && mantissa == 0) {
        return 0.0;
    }
    return std::ldexp(static_cast<double>(mantissa), exponent - 16383 - 63);
}

// Where an ID3v2 tag at the start of `b` ends, 0 when there is none.
std::size_t afterId3v2(const std::string &b)
{
    if (b.size() < 10 || b.compare(0, 3, "ID3") != 0) {
        return 0;
    }
    std::uint64_t tagSize = 0;
    for (std::size_t i = 6; i < 10; ++i) {
        tagSize = (tagSize << 7) | (static_cast<unsigned char>(b[i]) & 0x7FU);
    }
    const bool footer = (static_cast<unsigned char>(b[5]) & 0x10U) != 0;
    return 10 + tagSize + (footer ? 10 : 0);
}

// The sample rate a container's first bytes declare: FLAC's STREAMINFO
// (after an ID3v2 tag, which some encoders put in front of it), WAV's
// fmt chunk, AIFF's COMM chunk. Nullopt for none of those.
std::optional<int> rateOfContainer(const std::string &b)
{
    const std::size_t at = afterId3v2(b);
    if (b.size() >= at + 4 + 4 + 34 && b.compare(at, 4, "fLaC") == 0) {
        const std::size_t block = at + 4;
        const unsigned type = static_cast<unsigned char>(b[block]) & 0x7FU;
        const std::size_t length = (static_cast<std::size_t>(static_cast<unsigned char>(b[block + 1])) << 16)
            | (static_cast<std::size_t>(static_cast<unsigned char>(b[block + 2])) << 8)
            | static_cast<unsigned char>(b[block + 3]);
        // STREAMINFO is the first metadata block and exactly 34 bytes;
        // its sample rate is 20 bits at offset 10 of the block.
        if (type == 0 && length == 34) {
            const std::size_t s = block + 4;
            const int rate = (static_cast<unsigned char>(b[s + 10]) << 12)
                | (static_cast<unsigned char>(b[s + 11]) << 4) | (static_cast<unsigned char>(b[s + 12]) >> 4);
            if (rate > 0) {
                return rate;
            }
        }
        return std::nullopt;
    }
    if (b.size() >= 12 && b.compare(0, 4, "RIFF") == 0 && b.compare(8, 4, "WAVE") == 0) {
        for (std::size_t pos = 12; pos + 8 <= b.size();) {
            const std::string id = b.substr(pos, 4);
            const std::uint32_t size = le32(b, pos + 4);
            if (id == "fmt ") {
                if (pos + 8 + 8 > b.size()) {
                    return std::nullopt;
                }
                const std::uint32_t rate = le32(b, pos + 8 + 4);
                return rate > 0 ? std::optional<int>(static_cast<int>(rate)) : std::nullopt;
            }
            if (id == "data") {
                return std::nullopt;  // no fmt chunk before the audio
            }
            pos += 8 + size + (size & 1);
        }
        return std::nullopt;
    }
    if (b.size() >= 12 && b.compare(0, 4, "FORM") == 0
        && (b.compare(8, 4, "AIFF") == 0 || b.compare(8, 4, "AIFC") == 0)) {
        for (std::size_t pos = 12; pos + 8 <= b.size();) {
            const std::string id = b.substr(pos, 4);
            const std::uint32_t size = be32(b, pos + 4);
            if (id == "COMM") {
                if (pos + 8 + 18 > b.size()) {
                    return std::nullopt;
                }
                const double rate = extended80(b, pos + 8 + 8);
                return rate > 0.0 && rate < 1e9 ? std::optional<int>(static_cast<int>(std::llround(rate)))
                                                : std::nullopt;
            }
            if (id == "SSND") {
                return std::nullopt;  // no COMM chunk before the audio
            }
            pos += 8 + size + (size & 1);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

// The sample rate an audio stream's start declares, or nullopt. Reads a
// bounded header for the containers, then, for MPEG audio, the first
// frame's header through readMp3LeadIn (which jumps over any ID3v2 tags,
// seeking as it goes).
std::optional<int> sampleRateOfHeader(std::istream &in)
{
    char head[4096];
    in.read(head, static_cast<std::streamsize>(sizeof head));
    const std::string bytes(head, static_cast<std::size_t>(in.gcount()));
    if (const auto rate = rateOfContainer(bytes)) {
        return rate;
    }
    in.clear();
    in.seekg(0);
    if (const auto leadIn = readMp3LeadIn(in)) {
        return leadIn->sampleRate > 0 ? std::optional<int>(leadIn->sampleRate) : std::nullopt;
    }
    return std::nullopt;
}

}  // namespace

std::optional<int> sampleRateOfTrack(const std::string &filePath)
{
    const std::filesystem::path path = pathFromUtf8(filePath);
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return std::nullopt;
        }
        return sampleRateOfHeader(in);
    }
    if (auto entry = local::browsedBackupEntryFor(path)) {
        EntryBuffer buffer(std::move(*entry));
        std::istream in(&buffer);
        return sampleRateOfHeader(in);
    }
    return std::nullopt;
}

PlaybackShift playbackShiftFor(const std::optional<domain::Mp3LeadIn> &leadIn, bool correct, GridTimeline grid)
{
    PlaybackShift shift;
    if (!correct) {
        return shift;
    }
    if (!leadIn) {
        shift.known = false;
        return shift;
    }
    // rekordbox minus Engine: taking it off a rekordbox position gives
    // the Engine one, which is where the player hears that instant.
    const double toPlayback = -domain::engineToRekordboxOffsetMs(*leadIn);
    shift.cuesMs = toPlayback;
    shift.beatsMs = grid == GridTimeline::Rekordbox ? toPlayback : 0.0;
    return shift;
}

PlaybackShift playbackShiftFor(const std::string &filePath, GridTimeline grid)
{
    const bool correct = domain::MatchingPolicy::correctMp3CueTiming();
    if (!correct || !domain::hasMp3Extension(filePath)) {
        return {};
    }
    return playbackShiftFor(leadInOfTrack(filePath), correct, grid);
}

double cueToGridShiftMs(const std::string &filePath, GridTimeline grid)
{
    const PlaybackShift shift = playbackShiftFor(filePath, grid);
    return shift.cuesMs - shift.beatsMs;
}

std::optional<double> cueTimelineOffsetMs(const std::string &filePath)
{
    if (!domain::MatchingPolicy::correctMp3CueTiming() || !domain::hasMp3Extension(filePath)) {
        return 0.0;
    }
    const std::optional<domain::Mp3LeadIn> leadIn = leadInOfTrack(filePath);
    if (!leadIn) {
        return std::nullopt;
    }
    return domain::engineToRekordboxOffsetMs(*leadIn);
}

}  // namespace seabass::infrastructure::audio
