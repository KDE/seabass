// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What two decoders of one file may differ by and still be one decoder
// to the analysis: the rules ffmpeg_pcm_source_test and
// ffmpeg_decoders_test compare by.
//
// The reference is the FFmpeg inside Qt 6.8's Multimedia (7.1, libavcodec
// and libavformat major 61). The package carries the same, and the strict
// rule holds there: every sample the same, to the last digit. A developer
// machine may link a newer FFmpeg (Homebrew's 9.1 on the Mac, 2026-12-07),
// and two versions of a decoder are then not the same to the last digit:
// - AAC, MP3 and Vorbis are decoded through floating point, and the
//   decoders of two FFmpeg versions round the last bit differently: 1.9e-8
//   to 3e-8 between 9.1 and 7.1, over a third of the samples. Within 1e-6
//   is the same sound. FLAC, WAV and AIFF carry the stored numbers, and
//   two decoders that disagree on one of those are wrong, so those stay
//   exact.
// - libavformat newer than 7.1's applies an .m4a's edit list, the
//   encoder's priming and padding, and so decodes it up to one AAC frame
//   (1024 sample frames) shorter at the end: the true length (66150
//   samples of a 1.5 s file, where 7.1 gives 66560, 65 whole frames). Only
//   .m4a, only the end, only with such a library, and everything before
//   the tail still has to match: a start shifted by a sample differs at
//   nearly every sample, far beyond any tolerance, and is still refused.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>

namespace seabass::tests
{

inline bool endsWith(const std::string &text, const std::string &suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline bool lossyFormat(const std::string &path)
{
    return endsWith(path, ".mp3") || endsWith(path, ".m4a") || endsWith(path, ".ogg");
}

// How far a sample of one decoder may be from the other's.
inline double sampleTolerance(const std::string &path)
{
    return lossyFormat(path) ? 1e-6 : 0.0;
}

// FFmpeg's major from the decoder's version text, "lavc 63.24.100" -> 63;
// 0 when there is none to read.
inline int ffmpegMajor(const std::string &version)
{
    const auto space = version.find(' ');
    if (space == std::string::npos) {
        return 0;
    }
    try {
        return std::stoi(version.substr(space + 1));
    } catch (...) {
        return 0;
    }
}

// The reference's major (FFmpeg 7.1); a newer libavformat trims AAC.
inline constexpr int StrictFfmpegMajor = 61;
inline constexpr std::size_t AacFrameSamples = 1024;

// How many samples shorter than the reference `path` may decode, at its
// end only.
inline std::size_t allowedShorterTail(const std::string &path, int ffmpegMajor)
{
    return endsWith(path, ".m4a") && ffmpegMajor > StrictFfmpegMajor ? AacFrameSamples : 0;
}

// Whether `got` samples may stand for `expected`: as many, or fewer by
// at most `allowedTail`. Never more.
inline bool lengthAccepted(std::size_t got, std::size_t expected, std::size_t allowedTail)
{
    return got == expected || (got < expected && expected - got <= allowedTail);
}

struct SampleDifference
{
    std::size_t differing = 0;  // beyond the tolerance
    double worst = 0.0;
};

// Sample for sample over the common length.
inline SampleDifference compareSamples(std::span<const float> got, std::span<const float> expected, double tolerance)
{
    SampleDifference result;
    const std::size_t common = std::min(got.size(), expected.size());
    for (std::size_t s = 0; s < common; ++s) {
        const double difference = std::abs(static_cast<double>(got[s]) - static_cast<double>(expected[s]));
        result.worst = std::max(result.worst, difference);
        result.differing += difference > tolerance ? 1 : 0;
    }
    return result;
}

inline std::string shortNumber(double value)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.3g", value);
    return text;
}

}  // namespace seabass::tests
