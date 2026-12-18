// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// QtMultimediaPcmSource, the decoder behind the PcmSource port, against
// files whose samples are known:
//
//   - the click MP3s (tests/fixtures/mp3-click): each click at the sample
//     qt_decoder_timeline_test expects of the player's decoder, so the
//     port's sample 0 is the player's (Engine's) timeline;
//   - the WAVs of tests/fixtures/alignment: a-lead160.wav is a-ref.wav
//     behind 160 ms of silence, and comes back as exactly that;
//   - a synthetic track written as a WAV comes back sample for sample at
//     the same positions;
//   - read in pieces, it holds a few buffers and never the track;
//   - a file that is not there or not audio is an error, at once.
//
//   qt_multimedia_pcm_source_test CLICK_DIR ALIGNMENT_DIR SCRATCH_DIR
//
// No decoding backend is a FAIL, not a skip (docs/testing.md).

#include <QCoreApplication>
#include <QDir>
#include <QStringList>
#include <QtLogging>
#include <QElapsedTimer>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "domain/mp3_lead_in.hpp"
#include "domain/pcm_source.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/qt_decoder_start.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "synth_track/synth_track.hpp"

namespace
{
QStringList &loggedMessages()
{
    static QStringList messages;
    return messages;
}

void captureMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{
    loggedMessages() << message;
}
}  // namespace

using namespace seabass;
using infrastructure::audio::QtMultimediaPcmSource;

namespace decoder_start = seabass::infrastructure::audio::decoder_start;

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

// Every sample, read in pieces of an awkward size so that reads straddle
// the decoder's buffers.
std::vector<float> readInPieces(domain::PcmSource &source, std::size_t piece = 1237)
{
    std::vector<float> all;
    std::vector<float> chunk(piece);
    for (;;) {
        const std::size_t got = source.read(chunk);
        if (got == 0) {
            break;
        }
        all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    return all;
}

long loudestIn(const std::vector<float> &samples, long from, long to)
{
    long at = -1;
    float peak = 0.0F;
    for (long i = std::max(0L, from); i < std::min<long>(to, static_cast<long>(samples.size())); ++i) {
        if (std::fabs(samples[static_cast<std::size_t>(i)]) > peak) {
            peak = std::fabs(samples[static_cast<std::size_t>(i)]);
            at = i;
        }
    }
    return at;
}

// The expectation of qt_decoder_timeline_test, which measured the
// player's decoder on these files: 576 samples libmp3lame put in front,
// 529 of the decoder's own delay, less what the tag makes the decoder
// trim.
constexpr int LibMp3LameDelay = 576;
constexpr int DecoderDelay = 529;
constexpr long ToleranceSamples = 2;

void clickFiles(const std::string &dir)
{
    const char *const files[] = {
        "click-A-notag-44100.mp3",         "click-B-noencoder-44100.mp3",   "click-B-lavc-44100.mp3",
        "click-C-badcrc-44100.mp3",        "click-D-lame-44100.mp3",        "click-D-lame-48000.mp3",
        "click-D-lame-mono-44100.mp3",     "click-D-lame-mpeg2-22050.mp3",  "click-D-lame-crc-44100.mp3",
        "click-VBRI-44100.mp3",            "click-VBRI-modediffers-44100.mp3", "click-D-lame-junk-44100.mp3",
        "click-D-lame-id3junk-44100.mp3",  "click-D-lame-id3id3-44100.mp3", "click-D-lame-nocounts-44100.mp3",
        "click-VBRI-nocounts-44100.mp3",   "click-D-l399-44100.mp3",
    };
    for (const char *file : files) {
        const std::string path = dir + "/" + file;
        QtMultimediaPcmSource source(path);
        const std::vector<float> samples = readInPieces(source);
        if (!source.error().empty()) {
            check(false, std::string(file) + ": " + source.error());
            continue;
        }
        const auto leadIn = infrastructure::audio::readMp3LeadIn(path);
        if (!leadIn || leadIn->sampleRate != source.sampleRate()) {
            check(false, std::string(file) + ": lead-in unreadable or its rate is not the decoder's");
            continue;
        }
        const int rate = source.sampleRate();
        const long lead = LibMp3LameDelay + DecoderDelay
            + domain::samplesBeforeAudio(*leadIn, domain::Mp3Decoder::EngineFfmpegGapless);
        // The full-scale click at 1.5 s and the quarter one at 2.5 s.
        const long first = std::lround(1.5 * rate) + lead;
        const long second = std::lround(2.5 * rate) + lead;
        const long foundFirst = loudestIn(samples, 0, 2 * rate);
        const long foundSecond = loudestIn(samples, 2 * rate, 3 * rate);
        check(std::labs(foundFirst - first) <= ToleranceSamples,
              std::string(file) + ": click at " + std::to_string(foundFirst) + ", expected " + std::to_string(first));
        check(std::labs(foundSecond - second) <= ToleranceSamples,
              std::string(file) + ": second click at " + std::to_string(foundSecond) + ", expected "
                  + std::to_string(second));
        check(std::fabs(samples[static_cast<std::size_t>(std::max(0L, foundFirst))]) > 0.25F,
              std::string(file) + ": the click is loud");
    }
}

void alignmentWavs(const std::string &dir)
{
    QtMultimediaPcmSource refSource(dir + "/a-ref.wav");
    QtMultimediaPcmSource leadSource(dir + "/a-lead160.wav");
    const auto ref = readInPieces(refSource, 4096);
    const auto lead = readInPieces(leadSource, 333);
    check(refSource.error().empty() && leadSource.error().empty(),
          "alignment WAVs decode: " + refSource.error() + leadSource.error());
    check(refSource.sampleRate() == 11025 && leadSource.sampleRate() == 11025, "alignment WAVs: 11.025 kHz");
    // The data chunks hold 49612 and 51376 samples.
    check(ref.size() == 49612, "a-ref.wav: " + std::to_string(ref.size()) + " samples");
    check(lead.size() == 51376, "a-lead160.wav: " + std::to_string(lead.size()) + " samples");
    constexpr std::size_t Silence = 1764;  // 160 ms at 11.025 kHz
    bool silent = lead.size() > Silence;
    for (std::size_t i = 0; silent && i < Silence; ++i) {
        silent = lead[i] == 0.0F;
    }
    check(silent, "a-lead160.wav: 160 ms of silence in front");
    std::size_t differing = 0;
    for (std::size_t i = 0; i < ref.size() && i + Silence < lead.size(); ++i) {
        differing += ref[i] != lead[i + Silence] ? 1 : 0;
    }
    check(differing == 0, "a-lead160.wav is a-ref.wav 1764 samples on: " + std::to_string(differing) + " differ");
    double energy = 0.0;
    for (const float s : ref) {
        energy += static_cast<double>(s) * s;
    }
    check(energy > 1.0, "a-ref.wav is not silence");
}

void synthRoundTrip(const std::string &scratch, const std::string &presetName)
{
    auto spec = *synth::synthPreset(presetName);
    // Four bars are enough and keep the file small.
    spec.sections = {{"all", 4, true, true, true, true, true, false}};
    spec.tailMs = 500.0;
    const synth::SynthTrack track = synth::renderSynthTrack(spec);
    const std::string path = scratch + "/" + presetName + ".wav";
    std::string error;
    check(synth::writeWav16(path, track.samples, track.sampleRate, &error), presetName + ": WAV written " + error);

    QtMultimediaPcmSource source(path);
    const auto decoded = readInPieces(source);
    check(source.error().empty(), presetName + ": WAV decodes: " + source.error());
    check(source.sampleRate() == track.sampleRate, presetName + ": rate " + std::to_string(source.sampleRate()));
    check(decoded.size() == track.samples.size(),
          presetName + ": " + std::to_string(decoded.size()) + " samples back of " + std::to_string(track.samples.size()));
    // 16 bits: half a step of rounding, and the decoder's divisor
    // (32768 against the writer's 32767).
    double worst = 0.0;
    for (std::size_t i = 0; i < std::min(decoded.size(), track.samples.size()); ++i) {
        worst = std::max(worst, std::abs(static_cast<double>(decoded[i]) - track.samples[i]));
    }
    check(worst < 1e-4, presetName + ": every sample back where it was, worst difference " + std::to_string(worst));
}

void streaming(const std::string &dir)
{
    // 85 s at 11.025 kHz: 937000 samples, read a little at a time.
    QtMultimediaPcmSource source(dir + "/L-ref.flac");
    std::size_t total = 0;
    std::vector<float> chunk(512);
    for (;;) {
        const std::size_t got = source.read(chunk);
        if (got == 0) {
            break;
        }
        total += got;
    }
    check(source.error().empty(), "L-ref.flac decodes: " + source.error());
    check(total == 937125, "L-ref.flac: " + std::to_string(total) + " samples");
    // A second of audio at the most; the whole track would be 937125.
    check(source.peakHeldSamples() > 0 && source.peakHeldSamples() <= 11025,
          "streaming holds " + std::to_string(source.peakHeldSamples()) + " samples at most");
    std::cout << "L-ref.flac: " << total << " samples, at most " << source.peakHeldSamples() << " held\n";
}

void errors(const std::string &dir)
{
    QElapsedTimer timer;
    timer.start();
    QtMultimediaPcmSource missing(dir + "/no-such-file.mp3");
    std::vector<float> chunk(64);
    check(!missing.error().empty() && missing.sampleRate() == 0 && missing.read(chunk) == 0,
          "a missing file is an error");
    QtMultimediaPcmSource notAudio(dir + "/README.md");
    check(!notAudio.error().empty() && notAudio.read(chunk) == 0, "a file that is not audio is an error");
    check(timer.elapsed() < 5000,
          "errors come at once, not after the stall timeout: " + std::to_string(timer.elapsed()) + " ms");
}

// Everything a source gives, and its error.
std::vector<float> all(QtMultimediaPcmSource &source)
{
    std::vector<float> out;
    std::vector<float> chunk(4096);
    for (;;) {
        const std::size_t got = source.read(chunk);
        if (got == 0) {
            break;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    return out;
}

// A decoder that gives nothing before its first sample (the backend's
// fault that a sound file meets now and then) is opened again, and what
// comes then is the file, whole and from its first sample.
void opensAgain(const std::string &dir)
{
    const std::string file = dir + "/L-ref.flac";
    loggedMessages().clear();
    const QtMessageHandler beforePlain = qInstallMessageHandler(captureMessage);
    QtMultimediaPcmSource plain(file);
    qInstallMessageHandler(beforePlain);
    check(loggedMessages().isEmpty(), "a sound file that opens at the first start logs nothing: " + loggedMessages().join(" | ").toStdString());
    const std::vector<float> expected = all(plain);
    check(plain.error().empty() && plain.openAttempts() == 1 && expected.size() == 937125,
          "a sound file opens at the first attempt: " + std::to_string(plain.openAttempts()) + " " + plain.error());

    // One attempt and two attempts that give nothing (each waited for
    // 100 ms here, where the app waits three seconds): the next one has
    // the file, to the sample. The attempt that decodes keeps the
    // app's own times, so a slow runner does not look like the fault.
    for (int silent = 1; silent <= 2; ++silent) {
        decoder_start::setSilentAttemptsForTesting(silent, 100);
        QElapsedTimer timer;
        timer.start();
        loggedMessages().clear();
        const QtMessageHandler previous = qInstallMessageHandler(captureMessage);
        QtMultimediaPcmSource source(file);
        qInstallMessageHandler(previous);
        const qint64 opened = timer.elapsed();
        decoder_start::setSilentAttemptsForTesting(0);
        // The retry is logged, once, with the start it opened at (#153).
        check(loggedMessages().size() == 1 && loggedMessages().front().contains("gave nothing before its first sample")
                  && loggedMessages().front().contains("start " + QString::number(silent + 1)),
              std::to_string(silent) + " silent attempt(s) are logged once: " + loggedMessages().join(" | ").toStdString());
        check(source.error().empty() && source.sampleRate() == 11025,
              std::to_string(silent) + " silent attempt(s): the file is open after them: " + source.error());
        check(source.openAttempts() == silent + 1,
              std::to_string(silent) + " silent attempt(s): opened " + std::to_string(source.openAttempts()) + " times");
        // A coarse timer may ring a twentieth early.
        check(opened >= 90 * silent, std::to_string(silent) + " silent attempt(s) were each waited for: "
                                         + std::to_string(opened) + " ms");
        check(all(source) == expected, std::to_string(silent) + " silent attempt(s): the same samples as a plain decode");
    }

    // Three: given up, with the stall as the error and no samples, and
    // not tried a fourth time. The last attempt is waited for the whole
    // stall timeout (400 ms here) and not for the shorter time of the
    // two before it: 100 + 100 + 400.
    decoder_start::setSilentAttemptsForTesting(3, 100);
    QElapsedTimer timer;
    timer.start();
    loggedMessages().clear();
    const QtMessageHandler previous = qInstallMessageHandler(captureMessage);
    QtMultimediaPcmSource never(file, 400);
    qInstallMessageHandler(previous);
    check(loggedMessages().size() == 1 && loggedMessages().front().contains("3 starts in all"),
          "giving up after three is logged once: " + loggedMessages().join(" | ").toStdString());
    const qint64 gaveUp = timer.elapsed();
    decoder_start::setSilentAttemptsForTesting(0);
    std::vector<float> chunk(64);
    check(never.openAttempts() == 3 && never.sampleRate() == 0 && never.read(chunk) == 0
              && never.error().find("gave nothing for 400 ms") != std::string::npos,
          "three silent attempts are an error: " + std::to_string(never.openAttempts()) + " " + never.error());
    check(gaveUp >= 540, "the last attempt has the whole stall timeout: " + std::to_string(gaveUp) + " ms");

    // A file the decoder refuses is not a stall: refused once.
    QtMultimediaPcmSource notAudio(dir + "/README.md");
    check(!notAudio.error().empty() && notAudio.openAttempts() == 1,
          "a file that is not audio is not tried again: " + std::to_string(notAudio.openAttempts()));
    QtMultimediaPcmSource missing(dir + "/no-such-file.flac");
    check(missing.openAttempts() == 0, "a file that is not there is never opened");

    // And the source after a fault is an ordinary one again.
    QtMultimediaPcmSource after(file);
    check(after.openAttempts() == 1 && all(after) == expected, "the next source is not silenced");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 4) {
        std::cerr << "usage: qt_multimedia_pcm_source_test CLICK_DIR ALIGNMENT_DIR SCRATCH_DIR\n";
        return 2;
    }
    if (!QtMultimediaPcmSource::decodingAvailable()) {
        std::cerr << "FAILED: no audio decoding backend\n";
        return 1;
    }
    // The arguments as Qt has them, which on Windows are the wide ones and
    // not argv through the code page.
    const QString scratchRoot = QCoreApplication::arguments().at(3);
    QDir().mkpath(scratchRoot);
    QTemporaryDir scratch(scratchRoot + "/pcm-source-XXXXXX");
    if (!scratch.isValid()) {
        std::cerr << "FAILED: no scratch directory\n";
        return 1;
    }
    clickFiles(argv[1]);
    alignmentWavs(argv[2]);
    synthRoundTrip(scratch.path().toStdString(), "house-124");
    synthRoundTrip(scratch.path().toStdString(), "house-124-48k");
    streaming(argv[2]);
    errors(argv[2]);
    opensAgain(argv[2]);
    if (failures > 0) {
        std::cerr << failures << " check(s) FAILED\n";
        return 1;
    }
    std::cout << "qt_multimedia_pcm_source_test: all checks passed\n";
    return 0;
}
