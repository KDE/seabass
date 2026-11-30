// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "domain/pcm_source.hpp"

namespace seabass::infrastructure::audio
{

// What the decode of a file met on its way: damage the decoder left out
// and whether the audio came to its end. Counted beside the decode and
// read only: nothing here changes a decoded sample. Whether that is worth
// telling the person is the caller's rule (gui/edit/damaged_audio.hpp),
// not the decoder's. Frames are sample frames of the decoded audio at
// sampleRate.
struct DecodeDamage
{
    int sampleRate = 0;
    // Packets the decoder refused as damaged and left out, the decode
    // going on after each as a player's does.
    int damagedPackets = 0;
    // Where the first and the last of them sat in the decoded audio: the
    // frames decoded before it. Everything after the first is earlier
    // than it is in the file by what the packets held. 0 without damage.
    std::uint64_t firstDamageAtFrame = 0;
    std::uint64_t lastDamageAtFrame = 0;
    // The decoded audio's length.
    std::uint64_t decodedFrames = 0;
    // The length the file's container states, at the same rate; 0 where
    // it states none. Exact (FLAC's STREAMINFO total, a WAV's data size)
    // or an estimate (an MP3 without a length header, from its bit rate):
    // an estimate alone never says audio is missing.
    std::uint64_t statedFrames = 0;
    bool statedExact = false;
    // The decode stopped on an error before the end of the file.
    bool stoppedOnError = false;
};

// A source that can say what its decode met (DecodeDamage), beside
// domain::PcmSource. Answers once the last read has returned 0; std::
// nullopt before that, and from a decoder that does not know, which is
// "unknown" and never "undamaged": Qt Multimedia's source does not
// implement this and is unknown.
class DecodeDamageReporting
{
public:
    virtual ~DecodeDamageReporting() = default;
    virtual std::optional<DecodeDamage> decodeDamage() const { return std::nullopt; }
};

// What `source` says of its decode, std::nullopt for unknown (a source
// that does not report, as Qt Multimedia's). Inline: it asks the source
// only, so a caller links no decoder for it.
inline std::optional<DecodeDamage> decodeDamageOf(const domain::PcmSource &source)
{
    const auto *reporting = dynamic_cast<const DecodeDamageReporting *>(&source);
    return reporting != nullptr ? reporting->decodeDamage() : std::nullopt;
}

// The decoder an analysis reads a file through: the one on FFmpeg's
// libraries where this build has it (ffmpeg_pcm_source.hpp: one thread,
// nothing to race with), and Qt Multimedia's otherwise. Both give the
// same samples, which ffmpeg_pcm_source_test holds them to, so which one
// read a file is not part of an analysis's provenance.
std::unique_ptr<domain::PcmSource> openAnalysisPcmSource(const std::string &absoluteFilePath);

// Whether this build can decode at all.
bool analysisDecodingAvailable();

// Whether the decoder on FFmpeg's libraries is the one in use: true
// where this build has it, unless a test said otherwise. The classes
// that decode for something other than analysis ask it too (the silence
// probe, the alignment probe, the detail waveform), each keeping its Qt
// Multimedia path beside the other for builds without the libraries and
// for the tests that hold the two to the same answers.
bool ownDecoderInUse();

// The decoder on FFmpeg's libraries by its version ("lavc 60.31.102"),
// for a record of which decoder made a measurement; empty where it is
// not the one in use.
std::string ownDecoderVersion();

// For tests: decode through Qt Multimedia although this build has the
// other (false), or back (true). Nothing happens in a build without it.
void setOwnDecoderInUseForTesting(bool inUse);

}  // namespace seabass::infrastructure::audio
