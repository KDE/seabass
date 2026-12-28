// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The silence probe, the alignment probe and the detail waveform through
// the decoder on FFmpeg's libraries against the same three through Qt
// Multimedia: the same file must give the same answer through both, to
// the last digit and the last sample, or a duplicate lines up one way
// and not the other. Every audio file of the fixture folders is put
// through each, once with each decoder. Where the two are two versions
// of FFmpeg, decoder_comparison.hpp says what may differ (the last bit
// of a lossy sample, an AAC file's tail), and the three answers are held
// to that.
//
// usage: ffmpeg_decoders_test DIR...

#include <QCoreApplication>
#include <QDir>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/ffmpeg_audio_reader.hpp"
#include "infrastructure/audio/ffmpeg_pcm_source.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "decoder_comparison.hpp"
#include "infrastructure/audio/qt_multimedia_alignment_probe.hpp"
#include "infrastructure/audio/qt_multimedia_detail_waveform.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "infrastructure/audio/qt_multimedia_silence_probe.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::audio;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

struct Mono
{
    bool decoded = false;
    int sampleRate = 0;
    std::vector<float> samples;
    bool operator==(const Mono &other) const = default;
};

Mono detail(const std::string &path)
{
    Mono mono;
    mono.decoded = decodeMono(path, [&](const float *samples, std::size_t count, int sampleRate) {
        mono.sampleRate = sampleRate;
        mono.samples.insert(mono.samples.end(), samples, samples + count);
    });
    return mono;
}

// What the alignment probe kept of `ours` against `qt`: the same total
// (or shorter by the tail allowed), and the same sample at every index
// both hold, within `tolerance`. The pieces need not be cut alike: the
// middle one sits at half the file, and a file shorter by a tail has its
// middle a little earlier, so the pieces are compared where they overlap
// and may miss each other by a tail per piece, no more. With no tail
// allowed that is the old rule: the same pieces, the same samples.
bool sameKept(const std::shared_ptr<const seabass::domain::alignment::KeptSamples> &ours,
              const std::shared_ptr<const seabass::domain::alignment::KeptSamples> &qt, double tolerance,
              std::size_t allowedTail)
{
    using namespace seabass::tests;
    if (!ours || !qt) {
        return !ours && !qt;
    }
    if (!lengthAccepted(ours->total, qt->total, allowedTail) || ours->pieces.size() != qt->pieces.size()) {
        return false;
    }
    // The probe's own samples: decimated from the file's, so the last
    // ones of a shorter decode are made from a tail the longer one has
    // more of, and differ. Where a tail is allowed, that many of ours at
    // the very end are not compared; everything before them is.
    const std::size_t compared = ours->total > allowedTail ? ours->total - allowedTail : 0;
    std::size_t held = 0;
    std::size_t overlapped = 0;
    for (const auto &piece : ours->pieces) {
        held += piece.samples.size();
        for (const auto &other : qt->pieces) {
            const std::size_t from = std::max(piece.start, other.start);
            const std::size_t to = std::min(piece.start + piece.samples.size(), other.start + other.samples.size());
            if (from >= to) {
                continue;
            }
            const std::size_t until = std::min(to, std::max(from, compared));
            const std::span<const float> mine(piece.samples.data() + (from - piece.start), until - from);
            const std::span<const float> theirs(other.samples.data() + (from - other.start), until - from);
            if (compareSamples(mine, theirs, tolerance).differing > 0) {
                return false;
            }
            overlapped += to - from;
        }
    }
    std::size_t theirHeld = 0;
    for (const auto &other : qt->pieces) {
        theirHeld += other.samples.size();
    }
    const std::size_t slack = allowedTail * ours->pieces.size();
    return held - overlapped <= slack && theirHeld - overlapped <= slack;
}

// The same measurement of the silences: exactly, or with the file's end
// up to the tail allowed earlier (the total and the trailing silence,
// never the leading one).
bool sameSpan(const std::optional<seabass::domain::AudioContentSpan> &ours,
              const std::optional<seabass::domain::AudioContentSpan> &qt, double allowedTailSeconds)
{
    if (!ours || !qt) {
        return !ours && !qt;
    }
    if (ours->leadingSilenceSeconds != qt->leadingSilenceSeconds) {
        return false;
    }
    const auto shorterBy = [&](double mine, double theirs) { return mine == theirs || (mine < theirs && theirs - mine <= allowedTailSeconds); };
    return shorterBy(ours->totalSeconds, qt->totalSeconds) && shorterBy(ours->trailingSilenceSeconds, qt->trailingSilenceSeconds);
}

void compare(const std::string &path, const std::string &label)
{
    // Through Qt Multimedia.
    setOwnDecoderInUseForTesting(false);
    check(!ownDecoderInUse(), "the test can ask for Qt's decoder");
    const std::optional<seabass::domain::AudioContentSpan> qtSpan = QtMultimediaSilenceProbe(-60.0, 120000).measure(path);
    const auto qtKept = QtMultimediaAlignmentProbe().decoded(path);
    const Mono qtMono = detail(path);
    // And through FFmpeg's libraries.
    setOwnDecoderInUseForTesting(true);
    check(ownDecoderInUse(), "this build has the decoder on FFmpeg's libraries");
    const std::optional<seabass::domain::AudioContentSpan> span = QtMultimediaSilenceProbe(-60.0, 120000).measure(path);
    const auto kept = QtMultimediaAlignmentProbe().decoded(path);
    const Mono mono = detail(path);

    check(qtSpan.has_value() && qtKept && qtMono.decoded, label + ": Qt's decoder reads it for all three");
    using namespace seabass::tests;
    const double tolerance = sampleTolerance(path);
    const std::size_t tail = allowedShorterTail(path, ffmpegMajor(ownDecoderVersion()));
    const double tailSeconds = qtMono.sampleRate > 0 ? static_cast<double>(tail) / qtMono.sampleRate : 0.0;
    check(sameSpan(span, qtSpan, tailSeconds), label + ": the silence probe measures the same");
    const auto keptText = [](const std::shared_ptr<const seabass::domain::alignment::KeptSamples> &k) {
        if (!k) {
            return std::string("none");
        }
        std::string text = "total " + std::to_string(k->total) + ", pieces";
        for (const auto &piece : k->pieces) {
            text += " [" + std::to_string(piece.start) + " +" + std::to_string(piece.samples.size()) + "]";
        }
        return text;
    };
    // The probe keeps samples at its own rate (AnalysisRate), so a tail of
    // the file's frames is that many of its samples: twice as many for an
    // 11025 Hz file, half for 44100.
    const std::size_t keptTail = qtMono.sampleRate > 0
        ? static_cast<std::size_t>(std::ceil(static_cast<double>(tail) * seabass::domain::alignment::AnalysisRate / qtMono.sampleRate))
        : tail;
    check(sameKept(kept, qtKept, tolerance, keptTail),
          label + ": the alignment probe keeps the same samples (ours " + keptText(kept) + "; Qt " + keptText(qtKept) + ")");
    const auto [differing, worst] = compareSamples(mono.samples, qtMono.samples, tolerance);
    check(mono.decoded == qtMono.decoded && mono.sampleRate == qtMono.sampleRate
              && lengthAccepted(mono.samples.size(), qtMono.samples.size(), tail) && differing == 0,
          label + ": the detail waveform is fed the same samples (" + std::to_string(mono.samples.size()) + " against "
              + std::to_string(qtMono.samples.size()) + ", " + std::to_string(differing) + " differ by more than "
              + shortNumber(tolerance) + ", the worst by " + shortNumber(worst) + ")");
    std::cout << label << ": " << (span ? std::to_string(span->totalSeconds) : std::string("no span")) << " s, kept "
              << (kept ? kept->total : 0) << ", detail " << mono.samples.size() << " samples\n";
}

// A 16-bit stereo WAV of `seconds` of a ramp, written by the test: some
// megabytes, far more than libavformat reads into its buffer at once, so
// that the file is read in many pieces while it is decoded.
bool writeLongWav(const std::filesystem::path &file, std::uint32_t seconds)
{
    const std::uint32_t frames = 44100 * seconds;
    const std::uint32_t frameBytes = 4;
    std::ofstream out(file, std::ios::binary);
    const auto put = [&out](std::uint32_t value, int count) {
        for (int i = 0; i < count; ++i) {
            out.put(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
    };
    out.write("RIFF", 4);
    put(36 + frames * frameBytes, 4);
    out.write("WAVEfmt ", 8);
    put(16, 4);
    put(1, 2);
    put(2, 2);
    put(44100, 4);
    put(44100 * frameBytes, 4);
    put(frameBytes, 2);
    put(16, 2);
    out.write("data", 4);
    put(frames * frameBytes, 4);
    for (std::uint32_t i = 0; i < frames; ++i) {
        put(i & 0x7FFF, 2);
        put((i * 3) & 0x7FFF, 2);
    }
    return static_cast<bool>(out);
}

// The file read to its end through FfmpegAudioReader, with an
// `interrupted` that says true from the `interruptAfter`th chunk on
// (never where it is 0): the chunks and frames handed out, and the error.
struct ReadOutcome
{
    int chunks = 0;
    std::size_t frames = 0;
    std::string error;
};

ReadOutcome readInterrupted(const std::string &path, int interruptAfter)
{
    ReadOutcome outcome;
    FfmpegAudioReader reader(path, [&outcome, interruptAfter] { return interruptAfter > 0 && outcome.chunks >= interruptAfter; });
    while (const std::optional<FfmpegAudioReader::Chunk> chunk = reader.next()) {
        ++outcome.chunks;
        outcome.frames += chunk->frames;
    }
    outcome.error = reader.error();
    return outcome;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // The kept-samples rule on numbers: the last bit passes under a
    // tolerance, a start shifted by one sample never does, and a tail of
    // one AAC frame passes only where allowed.
    {
        using seabass::domain::alignment::KeptSamples;
        const auto make = [](std::size_t total, std::size_t middleStart, float offset, std::size_t shift) {
            auto kept = std::make_shared<KeptSamples>();
            kept->total = total;
            for (const std::size_t start : {std::size_t(0), middleStart}) {
                KeptSamples::Piece piece;
                piece.start = start;
                for (std::size_t s = 0; s < 3000; ++s) {
                    piece.samples.push_back(
                        static_cast<float>(std::sin(static_cast<double>(start + s + shift) * 0.01)) + offset);
                }
                kept->pieces.push_back(std::move(piece));
            }
            return std::shared_ptr<const KeptSamples>(kept);
        };
        const auto reference = make(66560, 33280, 0.0f, 0);
        check(sameKept(make(66560, 33280, 0.0f, 0), reference, 0.0, 0), "the same kept samples are the same");
        check(sameKept(make(66560, 33280, 2e-8f, 0), reference, 1e-6, 0), "the last bit is within the tolerance");
        check(!sameKept(make(66560, 33280, 2e-8f, 0), reference, 0.0, 0), "and not within none");
        check(!sameKept(make(66560, 33280, 0.0f, 1), reference, 1e-6, 1024), "a start shifted by one sample is refused");
        check(sameKept(make(66150, 33075, 0.0f, 0), reference, 1e-6, 1024),
              "a tail of one AAC frame, the middle a little earlier, is accepted where allowed");
        check(!sameKept(make(66150, 33075, 0.0f, 0), reference, 1e-6, 0), "and refused where not");
    }
    if (argc < 2) {
        std::cerr << "usage: ffmpeg_decoders_test DIR...\n";
        return 2;
    }
    // Qt's own, asked of a class that has no other decoder: the probes
    // say "available" for the decoder on FFmpeg's libraries too.
    if (!QtMultimediaPcmSource::decodingAvailable()) {
        std::cerr << "FAILED: no audio decoding backend to compare with\n";
        return 1;
    }
    int compared = 0;
    for (int i = 1; i < argc; ++i) {
        const QDir dir(QCoreApplication::arguments().at(i));
        const QStringList files =
            dir.entryList({"*.mp3", "*.flac", "*.wav", "*.m4a", "*.ogg", "*.aiff"}, QDir::Files, QDir::Name);
        check(!files.isEmpty(), std::string("audio files in ") + argv[i]);
        for (const QString &name : files) {
            compare(dir.filePath(name).toStdString(), name.toStdString());
            ++compared;
        }
    }
    // A file that is not there and one that is not audio: no answer from
    // any of the three, through the decoder on FFmpeg's libraries.
    setOwnDecoderInUseForTesting(true);
    for (const std::string &name : {std::string("/no-such-file.mp3"), std::string("/README.md")}) {
        const std::string path = std::string(argv[1]) + name;
        check(!QtMultimediaSilenceProbe().measure(path).has_value(), name + ": no silence span");
        check(!QtMultimediaAlignmentProbe().decoded(path), name + ": nothing kept for alignment");
        check(!detail(path).decoded, name + ": no detail waveform");
    }
    // What ends a decode early ends it through both decoders: a timeout
    // that has run out before the first sample, and a cancel after some.
    const std::string longFile = std::string(argv[1]) + "/L-ref.flac";
    for (const bool own : {false, true}) {
        setOwnDecoderInUseForTesting(own);
        const std::string through = own ? "FFmpeg: " : "Qt: ";
        check(!QtMultimediaSilenceProbe(-60.0, 0).measure(longFile).has_value(), through + "no silence span in no time");
        check(!QtMultimediaAlignmentProbe(0).decoded(longFile), through + "nothing kept for alignment in no time");
        std::size_t fed = 0;
        check(!decodeMono(longFile, [&](const float *, std::size_t count, int) { fed += count; }, {}, 0),
              through + "no detail waveform in no time");
        fed = 0;
        std::size_t fedAtCancel = 0;
        bool cancelSeen = false;
        const bool decoded = decodeMono(
            longFile, [&](const float *, std::size_t count, int) { fed += count; },
            [&] {
                if (fed >= 20000 && !cancelSeen) {
                    cancelSeen = true;
                    fedAtCancel = fed;
                }
                return cancelSeen;
            });
        check(!decoded && cancelSeen, through + "a cancelled detail waveform is no waveform");
        check(fed == fedAtCancel && fed < 937125,
              through + "and nothing is fed after the cancel: " + std::to_string(fed) + " then, " + std::to_string(fedAtCancel)
                  + " at the cancel");
    }
    setOwnDecoderInUseForTesting(true);

    // A read interrupted part of the way through the file is a failure,
    // never a clean end of a shorter file: a long WAV, read in many
    // pieces, and the FLAC fixture, each interrupted after a few chunks.
    const std::filesystem::path scratch = seabass::testing::scratchRoot() / "ffmpeg-decoders";
    std::filesystem::create_directories(scratch);
    const std::string longWav = seabass::pathToUtf8(scratch / "long-ramp.wav");
    // The question comes between pieces of a large cover too, not once
    // before all of it: a slow drive would be busy with it for long.
    {
        const std::string cover = std::string(1, '\0') + "image/jpeg" + std::string("\0\3\0", 3) + "\xff\xd8\xff" + std::string(1000000, 'c');
        const auto bigEndian = [](std::size_t n, int bits) {
            std::string out;
            for (int i = 3; i >= 0; --i) {
                out += static_cast<char>((n >> (bits * i)) & ((1U << bits) - 1U));
            }
            return out;
        };
        const std::string frame = "APIC" + bigEndian(cover.size(), 8) + std::string(2, '\0') + cover;
        std::ofstream file(scratch / "cover.mp3", std::ios::binary);
        file << "ID3" << std::string("\3\0\0", 3) << bigEndian(frame.size(), 7) << frame << std::string(5000, '\0');
        file.close();
        int asked = 0;
        const FfmpegAudioReader reader(seabass::pathToUtf8(scratch / "cover.mp3"), [&] {
            ++asked;
            return false;
        });
        check(asked >= 20, "a cover of a megabyte is read in pieces, asked " + std::to_string(asked) + " times");
    }
    check(writeLongWav(scratch / "long-ramp.wav", 60), "the long WAV is written");
    for (const std::string &path : {longWav, longFile}) {
        const ReadOutcome whole = readInterrupted(path, 0);
        check(whole.error.empty() && whole.chunks > 20, path + ": read whole, " + std::to_string(whole.chunks) + " chunks, error '"
                                                            + whole.error + "'");
        const ReadOutcome cut = readInterrupted(path, 3);
        check(!cut.error.empty(), path + ": an interrupted read is an error, not a clean end after " + std::to_string(cut.frames)
                                      + " of " + std::to_string(whole.frames) + " frames");
        check(cut.frames < whole.frames, path + ": and it stopped part of the way: " + std::to_string(cut.frames) + " of "
                                             + std::to_string(whole.frames) + " frames");
        std::cout << path << ": interrupted after " << cut.chunks << " chunks, " << cut.frames << " of " << whole.frames
                  << " frames: " << cut.error << "\n";
    }
    // The analysis decoder bounds each read: with no time at all, the
    // opening is interrupted and says it stalled.
    const FfmpegPcmSource stalled(longWav, 0);
    check(stalled.error().find("gave nothing for 0 ms") != std::string::npos,
          "the analysis decoder reports a stalled read: '" + stalled.error() + "'");
    const FfmpegPcmSource unstalled(longWav);
    check(unstalled.error().empty() && unstalled.sampleRate() == 44100,
          "and reads the same file with its own timeout: '" + unstalled.error() + "'");

    if (failures > 0) {
        std::cerr << failures << " check(s) FAILED over " << compared << " files\n";
        return 1;
    }
    std::cout << "ffmpeg_decoders_test: " << compared << " files, the same through both decoders\n";
    return 0;
}
