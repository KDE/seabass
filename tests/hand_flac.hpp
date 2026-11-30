// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// FLAC files written byte by byte, and the places in them a test damages:
// so that what a decoder must give, and where damage sits, is known
// without any encoder and without music in the repository. Shared by
// recording_encoder_test (the check of a kept recording) and
// decode_damage_test (what the analysis says of damaged audio).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"

namespace hand_flac
{

inline std::uint8_t flacCrc8(const std::uint8_t *p, std::size_t n)
{
    std::uint8_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint8_t>((crc & 0x80) != 0 ? (crc << 1) ^ 0x07 : crc << 1);
        }
    }
    return crc;
}

// A FLAC frame's CRC-16, over the whole frame before it.
inline std::uint16_t flacCrc16(const std::uint8_t *p, std::size_t n)
{
    std::uint16_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= static_cast<std::uint16_t>(p[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint16_t>((crc & 0x8000) != 0 ? (crc << 1) ^ 0x8005 : crc << 1);
        }
    }
    return crc;
}

// The FLAC frames of a file, found the way a decoder finds them: a sync
// code and a header whose CRC-8 is right. Used to damage a file at a place
// the test knows.
struct FrameHeader
{
    std::size_t offset = 0;
    std::size_t length = 0;
};

// The first frame header at or after `from`.
inline std::optional<FrameHeader> frameHeaderFrom(const std::string &bytes, std::size_t from)
{
    const auto *b = reinterpret_cast<const std::uint8_t *>(bytes.data());
    for (std::size_t i = from; i + 6 < bytes.size(); ++i) {
        if (b[i] != 0xFF || (b[i + 1] & 0xFE) != 0xF8) {
            continue;
        }
        const int sizeCode = b[i + 2] >> 4;
        const int rateCode = b[i + 2] & 0x0F;
        const int channelCode = b[i + 3] >> 4;
        const int depthCode = (b[i + 3] >> 1) & 0x07;
        if (sizeCode == 0 || rateCode == 15 || channelCode > 10 || depthCode == 3 || (b[i + 3] & 1) != 0) {
            continue;
        }
        std::size_t pos = i + 4;
        const std::uint8_t lead = b[pos];
        const std::size_t numberBytes = lead < 0x80 ? 1
            : (lead & 0xE0) == 0xC0                 ? 2
            : (lead & 0xF0) == 0xE0                 ? 3
            : (lead & 0xF8) == 0xF0                 ? 4
            : (lead & 0xFC) == 0xF8                 ? 5
            : (lead & 0xFE) == 0xFC                 ? 6
            : lead == 0xFE                          ? 7
                                                    : 0;
        if (numberBytes == 0) {
            continue;
        }
        pos += numberBytes;
        pos += sizeCode == 6 ? 1 : sizeCode == 7 ? 2 : 0;
        pos += rateCode == 12 ? 1 : (rateCode == 13 || rateCode == 14) ? 2 : 0;
        if (pos >= bytes.size() || flacCrc8(b + i, pos - i) != b[pos]) {
            continue;
        }
        return FrameHeader{i, pos + 1 - i};
    }
    return std::nullopt;
}

// Where the frames start: after "fLaC" and the metadata blocks.
inline std::optional<std::size_t> firstFrameOffset(const std::string &bytes)
{
    if (bytes.size() < 8 || bytes.compare(0, 4, "fLaC") != 0) {
        return std::nullopt;
    }
    std::size_t pos = 4;
    for (;;) {
        if (pos + 4 > bytes.size()) {
            return std::nullopt;
        }
        const auto *b = reinterpret_cast<const std::uint8_t *>(bytes.data()) + pos;
        const std::size_t length = (std::size_t{b[1]} << 16) | (std::size_t{b[2]} << 8) | b[3];
        pos += 4 + length;
        if ((b[0] & 0x80) != 0) {
            return pos;
        }
    }
}

// The samples of a written FLAC's frames: 1024 a frame, the last shorter.
inline constexpr std::uint64_t BlockFrames = 1024;
inline constexpr std::uint64_t Rate = 44100;

// A FLAC of `samples` written byte by byte, so that what a decoder must
// give is known without any encoder: STREAMINFO without an MD5, its total
// the number of sample frames, then frames of BlockFrames samples (the last
// one shorter) whose subframes are VERBATIM, every channel on its own, at
// 44.1 kHz. STREAMINFO says `bits`; the frames say `frameBits` and hold
// samples of that width, which is `bits` unless a test wants the two to
// disagree. A frame's number is FLAC's UTF-8 of it: one byte under 128,
// more above, so a file may be minutes long.
inline bool writeHandFlac(const std::string &path, int bits, int channels, const std::vector<std::int32_t> &samples,
                          int frameBits = 0)
{
    if (frameBits == 0) {
        frameBits = bits;
    }
    const std::uint64_t frames = samples.size() / static_cast<std::size_t>(channels);
    if (frames == 0 || (frames + BlockFrames - 1) / BlockFrames > 0x7FFFFFFFULL) {
        return false;
    }
    std::vector<std::uint8_t> out = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
    const auto put = [&out](std::uint64_t value, int bytes) {
        for (int b = bytes - 1; b >= 0; --b) {
            out.push_back(static_cast<std::uint8_t>((value >> (8 * b)) & 0xFF));
        }
    };
    put(BlockFrames, 2);
    put(BlockFrames, 2);
    put(0, 3);
    put(0, 3);
    put((Rate << 44) | (static_cast<std::uint64_t>(channels - 1) << 41) | (static_cast<std::uint64_t>(bits - 1) << 36)
            | frames,
        8);
    put(0, 8);
    put(0, 8);
    // The sample size from its code for 16 and 24 bit; for 32 bit "as
    // STREAMINFO says": the frame's own code for 32 bit is newer than
    // some decoders.
    const int depthCode = frameBits == 16 ? 4 : frameBits == 24 ? 6 : 0;
    std::uint64_t number = 0;
    for (std::uint64_t first = 0; first < frames; first += BlockFrames, ++number) {
        const std::uint64_t count = std::min(BlockFrames, frames - first);
        const std::size_t start = out.size();
        out.push_back(0xFF);
        out.push_back(0xF8);
        out.push_back(0x79);  // the block size at the end of the header (7), 44.1 kHz (9)
        out.push_back(static_cast<std::uint8_t>(((channels - 1) << 4) | (depthCode << 1)));
        // The frame's number in UTF-8, as FLAC writes it.
        if (number < 0x80) {
            out.push_back(static_cast<std::uint8_t>(number));
        } else {
            int continuation = number < 0x800 ? 1 : number < 0x10000 ? 2 : number < 0x200000 ? 3 : number < 0x4000000 ? 4 : 5;
            const std::uint8_t lead = static_cast<std::uint8_t>(0xFF00 >> (continuation + 1));
            out.push_back(static_cast<std::uint8_t>(lead | (number >> (6 * continuation))));
            while (continuation-- > 0) {
                out.push_back(static_cast<std::uint8_t>(0x80 | ((number >> (6 * continuation)) & 0x3F)));
            }
        }
        put(count - 1, 2);
        out.push_back(flacCrc8(out.data() + start, out.size() - start));
        for (int c = 0; c < channels; ++c) {
            out.push_back(0x02);  // VERBATIM, no wasted bits
            for (std::uint64_t f = first; f < first + count; ++f) {
                put(static_cast<std::uint32_t>(samples[f * static_cast<std::uint64_t>(channels) + static_cast<std::uint64_t>(c)]),
                    frameBits / 8);
            }
        }
        put(flacCrc16(out.data() + start, out.size() - start), 2);
    }
    std::ofstream file(seabass::pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(file);
}

inline std::string readAllBytes(const std::string &path)
{
    std::ifstream in(seabass::pathFromUtf8(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

inline bool writeAllBytes(const std::string &path, const std::string &bytes)
{
    std::ofstream out(seabass::pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

// Every frame header of a written file, in order.
inline std::vector<FrameHeader> frameHeaders(const std::string &bytes)
{
    std::vector<FrameHeader> headers;
    const std::optional<std::size_t> first = firstFrameOffset(bytes);
    std::size_t at = first ? *first : bytes.size();
    while (const std::optional<FrameHeader> header = frameHeaderFrom(bytes, at)) {
        headers.push_back(*header);
        at = header->offset + header->length;
    }
    return headers;
}

// Damage the decoder notices for itself, in frame `index` of a file
// writeHandFlac() wrote: the padding bit of its first subframe set, which
// no FLAC has. The frame's header, and so the place of every frame, stays
// as it was. False when there is no such frame.
inline bool breakFrame(const std::string &path, std::size_t index)
{
    std::string bytes = readAllBytes(path);
    const std::vector<FrameHeader> headers = frameHeaders(bytes);
    if (index >= headers.size() || headers[index].offset + headers[index].length >= bytes.size()) {
        return false;
    }
    const std::size_t subframe = headers[index].offset + headers[index].length;
    bytes[subframe] = static_cast<char>(bytes[subframe] | 0x80);
    return writeAllBytes(path, bytes);
}

// The same damage in every `step`-th frame from `from` up to `to` (not
// included), in one pass over the file, each broken frame's CRC-16
// written anew over it. With step 1, FFmpeg's FLAC parser takes the whole
// broken run for one packet, which its decoder refuses once (measured
// with lavc 60); with step 2 each broken frame is refused on its own (with
// the good one after it), as a decoder meets a file broken all along from
// some point on: that is how a test reaches the most damaged packets a
// decoder takes.
inline bool breakFrames(const std::string &path, std::size_t from, std::size_t to, std::size_t step = 1)
{
    std::string bytes = readAllBytes(path);
    const std::vector<FrameHeader> headers = frameHeaders(bytes);
    if (from >= to || to > headers.size() || step == 0) {
        return false;
    }
    auto *b = reinterpret_cast<std::uint8_t *>(bytes.data());
    for (std::size_t index = from; index < to; index += step) {
        const std::size_t start = headers[index].offset;
        const std::size_t subframe = start + headers[index].length;
        const std::size_t end = index + 1 < headers.size() ? headers[index + 1].offset : bytes.size();
        if (subframe + 2 >= end) {
            return false;
        }
        b[subframe] = static_cast<std::uint8_t>(b[subframe] | 0x80);
        const std::uint16_t crc = flacCrc16(b + start, end - 2 - start);
        b[end - 2] = static_cast<std::uint8_t>(crc >> 8);
        b[end - 1] = static_cast<std::uint8_t>(crc & 0xFF);
    }
    return writeAllBytes(path, bytes);
}

// Every byte from frame `index` on made zero, the file as long as before:
// what a stick's broken sectors leave, with STREAMINFO still stating the
// whole length. The decoder finds no frame in the zeros and ends there.
inline bool zeroFromFrame(const std::string &path, std::size_t index)
{
    std::string bytes = readAllBytes(path);
    const std::vector<FrameHeader> headers = frameHeaders(bytes);
    if (index >= headers.size()) {
        return false;
    }
    std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(headers[index].offset), bytes.end(), '\0');
    return writeAllBytes(path, bytes);
}

// The file cut right before frame `index`: whole frames only, fewer of
// them, while STREAMINFO still states the whole length.
inline bool cutBeforeFrame(const std::string &path, std::size_t index)
{
    const std::string bytes = readAllBytes(path);
    const std::vector<FrameHeader> headers = frameHeaders(bytes);
    if (index >= headers.size()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::resize_file(seabass::pathFromUtf8(path), headers[index].offset, ec);
    return !ec;
}

// A 16 bit mono track of `seconds` that an analyser hears a tempo in: a
// kick on every beat at `bpm`, the first at 0.25 s, a 60 Hz thump that
// dies away in 150 ms (as the import's tests make theirs).
inline std::vector<std::int32_t> kickTrain(double seconds, double bpm)
{
    const std::size_t frames = static_cast<std::size_t>(seconds * static_cast<double>(Rate));
    std::vector<std::int32_t> samples(frames, 0);
    const double beat = 60.0 / bpm * static_cast<double>(Rate);
    for (double at = 0.25 * static_cast<double>(Rate); at < static_cast<double>(frames); at += beat) {
        for (std::size_t i = 0; i < 6615 && static_cast<std::size_t>(at) + i < frames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(Rate);
            samples[static_cast<std::size_t>(at) + i] =
                static_cast<std::int32_t>(24000.0 * std::exp(-t * 30.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * t));
        }
    }
    return samples;
}

}  // namespace hand_flac
