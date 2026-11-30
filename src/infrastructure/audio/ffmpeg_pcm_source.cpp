// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/ffmpeg_pcm_source.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

#include "infrastructure/audio/ffmpeg_audio_reader.hpp"

namespace seabass::infrastructure::audio
{

struct FfmpegPcmSource::State
{
    State(const std::string &file, int stallTimeoutMs)
        : stallTimeout(stallTimeoutMs)
        , callStarted(std::chrono::steady_clock::now())
        , reader(file, [this] { return stalledNow(); })
    {
    }

    // How long one call into the reader (the opening, or one next()) may
    // read before it is interrupted. Declared before the reader, which
    // asks stalledNow() while it is being constructed.
    std::chrono::milliseconds stallTimeout;
    std::chrono::steady_clock::time_point callStarted;
    bool stalled = false;

    bool stalledNow()
    {
        if (std::chrono::steady_clock::now() - callStarted >= stallTimeout) {
            stalled = true;
        }
        return stalled;
    }

    // The reader's error, or the stall's where the stall ended the read.
    std::string readerError() const
    {
        if (stalled) {
            return "reading the file gave nothing for " + std::to_string(stallTimeout.count()) + " ms";
        }
        return reader.error();
    }

    FfmpegAudioReader reader;
    int sampleRate = 0;
    std::string error;
    // Decoded and not yet read: samples[position..].
    std::vector<float> samples;
    std::size_t position = 0;
    bool finished = false;

    // The next frame as the mono mix the analyser hears, as
    // QtMultimediaPcmSource's: the mean of the channels.
    void decodeMore()
    {
        samples.clear();
        position = 0;
        while (samples.empty() && !finished && error.empty()) {
            callStarted = std::chrono::steady_clock::now();
            const std::optional<FfmpegAudioReader::Chunk> chunk = reader.next();
            if (!chunk) {
                error = readerError();
                finished = true;
                return;
            }
            if (sampleRate == 0) {
                sampleRate = chunk->sampleRate;
            } else if (chunk->sampleRate != sampleRate) {
                error = "the decoder changed the sample rate part of the way through";
                return;
            }
            samples.reserve(chunk->frames);
            const std::size_t channels = static_cast<std::size_t>(chunk->channels);
            for (std::size_t frame = 0; frame < chunk->frames; ++frame) {
                double sum = 0.0;
                for (std::size_t channel = 0; channel < channels; ++channel) {
                    sum += chunk->samples[frame * channels + channel];
                }
                samples.push_back(static_cast<float>(sum / static_cast<double>(channels)));
            }
        }
    }
};

FfmpegPcmSource::FfmpegPcmSource(const std::string &absoluteFilePath, int stallTimeoutMs)
    : d(std::make_unique<State>(absoluteFilePath, stallTimeoutMs))
{
    d->error = d->readerError();
    if (!d->error.empty()) {
        return;
    }
    d->decodeMore();
    if (d->sampleRate == 0 && d->error.empty()) {
        d->error = "the decoder gave no audio";
    }
}

FfmpegPcmSource::~FfmpegPcmSource() = default;

int FfmpegPcmSource::sampleRate() const
{
    return d->sampleRate;
}

std::size_t FfmpegPcmSource::read(std::span<float> out)
{
    std::size_t written = 0;
    while (written < out.size()) {
        if (d->position >= d->samples.size()) {
            if (d->finished || !d->error.empty()) {
                break;
            }
            d->decodeMore();
            if (d->position >= d->samples.size()) {
                break;
            }
        }
        const std::size_t count = std::min(out.size() - written, d->samples.size() - d->position);
        std::copy_n(d->samples.begin() + static_cast<std::ptrdiff_t>(d->position), count,
                    out.begin() + static_cast<std::ptrdiff_t>(written));
        d->position += count;
        written += count;
    }
    return written;
}

std::string FfmpegPcmSource::error() const
{
    return d->error;
}

int FfmpegPcmSource::damagedPackets() const
{
    return d->reader.damagedPackets();
}

std::optional<DecodeDamage> FfmpegPcmSource::decodeDamage() const
{
    // Until the decode has ended the counts are part of the way through:
    // no answer rather than a wrong one.
    const bool ended = d->finished || !d->error.empty();
    if (!ended || d->position < d->samples.size()) {
        return std::nullopt;
    }
    const FfmpegAudioReader::Damage met = d->reader.damage();
    DecodeDamage damage;
    damage.sampleRate = d->sampleRate > 0 ? d->sampleRate : met.sampleRate;
    damage.damagedPackets = met.packets;
    damage.firstDamageAtFrame = met.firstAtFrame;
    damage.lastDamageAtFrame = met.lastAtFrame;
    damage.decodedFrames = met.framesGiven;
    // Stated at the container's rate, which is the decoder's for every
    // format this reads; a stream that says another is left unstated
    // rather than compared at the wrong rate.
    if (met.sampleRate == damage.sampleRate) {
        damage.statedFrames = met.statedFrames;
        damage.statedExact = met.statedExact;
    }
    damage.stoppedOnError = !d->error.empty();
    return damage;
}

}  // namespace seabass::infrastructure::audio
