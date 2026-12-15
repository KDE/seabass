// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// Analyzes a WAV file (16-bit integer or 32-bit float PCM, any number of
// channels) and prints its tempo, key and the first beats. The library
// takes samples, not files, so this reads the WAV itself; with a decoder
// of your own the only change is where `samples` comes from.
//
//   musicanalyze_example track.wav
//   musicanalyze_example --demo        (a made-up track at 128 BPM)
//
// analyze() below takes the whole track. For audio that arrives in pieces
// use musicanalyze::Analyzer instead, with the same result:
//
//   musicanalyze::Analyzer analyzer(sampleRateHz);
//   while (decoderHasMore) analyzer.feed(piece);   // std::span<const float>
//   const musicanalyze::Analysis found = analyzer.finish();

#include <musicanalyze/analysis.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{

struct Audio
{
    std::vector<float> mono;
    int sampleRateHz = 0;
};

std::uint32_t le32(const unsigned char *p)
{
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

std::uint16_t le16(const unsigned char *p)
{
    return std::uint16_t(p[0] | p[1] << 8);
}

// Reads the chunks of a RIFF/WAVE file and mixes the channels down to one.
bool readWav(const std::string &path, Audio &out, std::string &error)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
        error = "not a RIFF/WAVE file";
        return false;
    }
    int format = 0;
    int channels = 0;
    int bits = 0;
    for (std::size_t at = 12; at + 8 <= bytes.size();) {
        const unsigned char *chunk = bytes.data() + at;
        const std::size_t size = std::min<std::size_t>(le32(chunk + 4), bytes.size() - at - 8);
        if (std::memcmp(chunk, "fmt ", 4) == 0 && size >= 16) {
            format = le16(chunk + 8);
            channels = le16(chunk + 10);
            out.sampleRateHz = int(le32(chunk + 12));
            bits = le16(chunk + 22);
            if (format == 0xFFFE) {
                if (size < 40) {
                    error = "WAVE_FORMAT_EXTENSIBLE without its sub-format";
                    return false;
                }
                format = le16(chunk + 8 + 24);  // the first two bytes of the sub-format GUID
            }
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            if (format == 0) {
                error = "data chunk before the fmt chunk, or no fmt chunk";
                return false;
            }
            const bool isFloat = format == 3 && bits == 32;
            if (channels < 1 || !(isFloat || (format == 1 && bits == 16))) {
                error = "only 16-bit integer and 32-bit float PCM are read";
                return false;
            }
            const std::size_t width = bits / 8;
            const std::size_t frames = size / (width * std::size_t(channels));
            out.mono.assign(frames, 0.0f);
            for (std::size_t i = 0; i < frames; ++i) {
                float sum = 0.0f;
                for (int c = 0; c < channels; ++c) {
                    const unsigned char *p = chunk + 8 + (i * std::size_t(channels) + std::size_t(c)) * width;
                    if (isFloat) {
                        const std::uint32_t raw = le32(p);
                        float value;
                        std::memcpy(&value, &raw, sizeof value);
                        sum += value;
                    } else {
                        sum += float(std::int16_t(le16(p))) / 32768.0f;
                    }
                }
                out.mono[i] = sum / float(channels);
            }
            return true;
        }
        at += 8 + size + (size & 1);
    }
    error = "no audio in the file";
    return false;
}

// Thirty seconds of kicks and off-beat hats at 128 BPM, so the example
// runs without a file. A steady A minor chord (A, C, E) lies under it so
// that there is a pitch to read a key from; the key means nothing more
// than that here.
Audio demoTrack()
{
    Audio audio;
    audio.sampleRateHz = 44100;
    const double bpm = 128.0;
    const double beat = 60.0 / bpm;
    audio.mono.assign(std::size_t(30 * audio.sampleRateHz), 0.0f);
    const double pi = 3.14159265358979323846;
    for (std::size_t i = 0; i < audio.mono.size(); ++i) {
        const double t = double(i) / audio.sampleRateHz;
        const double sinceBeat = std::fmod(t, beat);
        const double sinceOff = std::fmod(t + beat / 2.0, beat);
        const double kick = std::sin(2.0 * pi * (50.0 * sinceBeat + 60.0 * (1.0 - std::exp(-30.0 * sinceBeat)) / 30.0)) * std::exp(-12.0 * sinceBeat);
        const double hat = std::sin(2.0 * pi * 7000.0 * sinceOff) * std::exp(-90.0 * sinceOff);
        const double pad = std::sin(2.0 * pi * 220.0 * t) + std::sin(2.0 * pi * 261.63 * t) + std::sin(2.0 * pi * 329.63 * t);
        audio.mono[i] = float(0.6 * kick + 0.2 * hat + 0.1 * pad);
    }
    return audio;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <file.wav> | --demo\n", argv[0]);
        return 2;
    }
    Audio audio;
    if (std::strcmp(argv[1], "--demo") == 0) {
        audio = demoTrack();
    } else {
        std::string error;
        if (!readWav(argv[1], audio, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
            return 1;
        }
    }

    const musicanalyze::Analysis found = musicanalyze::analyze(audio.mono, audio.sampleRateHz);
    if (!found.grid.isValid()) {
        std::fprintf(stderr, "no grid: %s\n", musicanalyze::errorString(found.grid.error));
        return 1;
    }

    std::printf("musicanalyze %s, grid revision %d\n", musicanalyze::version(), found.revisions.grid);
    std::printf("tempo: %.2f BPM (%zu beats, confidence %.2f%s)\n", found.grid.usualBpm, found.grid.beats.size(),
                found.grid.confidence, found.grid.shape == musicanalyze::GridShape::FollowTempo ? ", follows a moving tempo" : "");
    if (found.key.key) {
        std::printf("key: %s (margin %.3f)\n", musicanalyze::keyName(*found.key.key).c_str(), found.key.margin);
    } else {
        std::printf("key: none could be read\n");
    }
    std::printf("waveform: %zu entries\n", found.waveform.entries.size());
    const std::size_t shown = std::min<std::size_t>(4, found.grid.beats.size());
    for (std::size_t i = 0; i < shown; ++i) {
        std::printf("beat %zu at %.1f ms\n", i + 1, found.grid.beats[i].timeMs);
    }
    return 0;
}
