// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace seabass::infrastructure::audio
{

// A file's audio through FFmpeg's libraries directly (libavformat,
// libavcodec), a decoded frame at a time, as floats with the file's own
// channels side by side: what Qt Multimedia's QAudioDecoder hands over
// when asked for floats, without its threads (ffmpeg_pcm_source.hpp says
// why that matters, and what is and is not the same between the two).
// Or as the decoder's own integers (nextIntegers()), for a check that
// compares every bit.
//
// One thread, the caller's: a packet is read, decoded and converted when
// next() is called. Needs no QCoreApplication and no event loop.
class FfmpegAudioReader
{
public:
    // Opens the file; error() says why not.
    //
    // `interrupted` is asked while a read of the file is going on, the
    // opening included, and ends it when it says true: next() then has
    // nothing more and error() says the read failed. It is how a caller
    // keeps its timeout and its cancel on a stick that has stopped
    // answering, where a read would otherwise last as long as the
    // system lets it. Called often, before every read: it should be
    // quick, or take its time to hold the reading up.
    explicit FfmpegAudioReader(const std::string &absoluteFilePath, std::function<bool()> interrupted = {});

    // The libraries doing the decoding, for a record of which decoder a
    // measurement was made with: "lavc 60.31.102".
    static std::string libraryVersion();
    ~FfmpegAudioReader();
    FfmpegAudioReader(const FfmpegAudioReader &) = delete;
    FfmpegAudioReader &operator=(const FfmpegAudioReader &) = delete;

    struct Chunk
    {
        // frames * channels values: frame 0's channels, then frame 1's.
        // Each a sample rounded to a float, -1 to 1. Good until the next
        // call of next().
        const float *samples = nullptr;
        std::size_t frames = 0;
        int channels = 0;
        int sampleRate = 0;
    };

    // The next decoded frame; none at the end of the audio, or after a
    // failure, when error() is not empty.
    std::optional<Chunk> next();

    struct IntegerChunk
    {
        // frames * channels values, side by side as in Chunk. Each the
        // decoder's own sample at the stream's bit depth, as a signed
        // integer: -32768 to 32767 at 16 bit, -8388608 to 8388607 at 24.
        // Good until the next call of next() or nextIntegers().
        const std::int32_t *samples = nullptr;
        std::size_t frames = 0;
        int channels = 0;
        int sampleRate = 0;
        int bitsPerSample = 0;
    };

    // The next decoded frame as the decoder's integers, never by way of
    // a float: for a check that compares every bit (a FLAC against the
    // recording it was encoded from). FLAC's decoder and signed PCM's
    // hand 16 bit integers for up to 16 bits and 32 bit ones above, a
    // smaller sample shifted up to the top (read in their sources, and
    // FLAC's measured); the shift is undone by the stream's bit depth as
    // the decoder states it. Other decoders are not known to do the
    // same, and one that kept a smaller sample at the bottom would give
    // wrong values without an error, so this reads FLAC and signed PCM
    // (16, 24, 32 bit) only: any other decoder is an error. So is a frame
    // that is not 16 or 32 bit integers, a decoder that does not state
    // its bit depth, or a sample with bits set below that depth: never
    // converted. PCM's decoder states its depth for 24 and 32 bit only,
    // so a 16 bit WAV is refused for that today; nothing here reads one.
    // Otherwise as next(), with the same file position: a caller uses
    // one of the two.
    std::optional<IntegerChunk> nextIntegers();

    std::string error() const;

    // The file's length as its container says it, in ms; 0 where it does
    // not say.
    long long durationMs() const;

    // Packets the decoder refused as damaged and that were left out (the
    // decode goes on after one, as a player's does). Not 0: the audio
    // after the first of them is not where it is in the file.
    int damagedPackets() const;

    // What the decode met on its way, for a caller that says so to the
    // person (analysis_pcm_source.hpp, DecodeDamage): counted and read
    // only, never a reason to decode anything differently. Frames are
    // sample frames (one sample of every channel) of the decoded audio,
    // the frames handed out by next() or nextIntegers() so far.
    struct Damage
    {
        // damagedPackets().
        int packets = 0;
        // How many frames had been handed out when the first and the last
        // damaged packet was left out: where each sits in the decoded
        // audio. 0 while packets is 0.
        std::uint64_t firstAtFrame = 0;
        std::uint64_t lastAtFrame = 0;
        // Every frame handed out so far.
        std::uint64_t framesGiven = 0;
        // The audio stream's length as the container states it, in frames
        // at the stream's sample rate; 0 where it states none.
        std::uint64_t statedFrames = 0;
        // That statement is the stream's own count (libavformat took the
        // length from the stream, AVFMT_DURATION_FROM_STREAM: FLAC's
        // STREAMINFO total, a WAV's data size, an MP3's length header)
        // and not an estimate from the bit rate (an MP3 without a length
        // header).
        bool statedExact = false;
        // The stream's sample rate as the container states it; 0 unknown.
        int sampleRate = 0;
    };
    Damage damage() const;

private:
    struct State;
    std::unique_ptr<State> d;
};

}  // namespace seabass::infrastructure::audio
