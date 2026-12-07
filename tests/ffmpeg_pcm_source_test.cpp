// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The FFmpeg decoder of our own against the one the app uses: the same
// file must give the same samples through both, to the last one, or an
// analysis made through the one is not the analysis made through the
// other. Every audio file of the two fixture folders is compared. Where
// the two are two versions of FFmpeg, decoder_comparison.hpp says what
// may differ (the last bit of a lossy sample, an AAC file's tail).
//
// usage: ffmpeg_pcm_source_test DIR...
//        ffmpeg_pcm_source_test --files FILE...   (any files, with the time each decoder took)

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLoggingCategory>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include <fcntl.h>
#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

extern "C" {
#include <libavutil/log.h>
}

#include "infrastructure/audio/ffmpeg_audio_reader.hpp"
#include "infrastructure/audio/ffmpeg_pcm_source.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "decoder_comparison.hpp"

using namespace seabass::infrastructure::audio;

namespace
{

int failures = 0;

// The seabass.ffmpeg category's messages with the level they came out
// at, captured while the message handler below is installed.
struct CapturedMessage
{
    QtMsgType type;
    std::string text;
};

std::vector<CapturedMessage> *capturedFfmpegLogs = nullptr;

void captureFfmpegCategory(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    if (capturedFfmpegLogs != nullptr && context.category != nullptr && std::string(context.category) == "seabass.ffmpeg") {
        capturedFfmpegLogs->push_back(CapturedMessage{type, message.toStdString()});
    }
}

// Everything written to file descriptor 2 goes into a file from
// construction until restore(): what a library prints by itself, which
// no Qt message handler sees.
class StderrCapture
{
public:
    explicit StderrCapture(const QString &path)
    {
        std::fflush(stderr);
#if defined(_WIN32)
        m_stderr = _fileno(stderr);
        m_saved = _dup(m_stderr);
        // The wide name: _open would read the bytes as the ANSI code page.
        const int file =
            _wopen(path.toStdWString().c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
        m_active = m_saved >= 0 && file >= 0 && _dup2(file, m_stderr) == 0;
        if (file >= 0) {
            _close(file);
        }
#else
        m_stderr = STDERR_FILENO;
        m_saved = dup(m_stderr);
        const int file = open(path.toUtf8().constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        m_active = m_saved >= 0 && file >= 0 && dup2(file, m_stderr) >= 0;
        if (file >= 0) {
            close(file);
        }
#endif
    }

    ~StderrCapture()
    {
        restore();
    }

    StderrCapture(const StderrCapture &) = delete;
    StderrCapture &operator=(const StderrCapture &) = delete;

    bool active() const
    {
        return m_active;
    }

    void restore()
    {
        std::fflush(stderr);
#if defined(_WIN32)
        if (m_active) {
            _dup2(m_saved, m_stderr);
        }
        if (m_saved >= 0) {
            _close(m_saved);
        }
#else
        if (m_active) {
            dup2(m_saved, m_stderr);
        }
        if (m_saved >= 0) {
            close(m_saved);
        }
#endif
        m_active = false;
        m_saved = -1;
    }

private:
    int m_stderr = -1;
    int m_saved = -1;
    bool m_active = false;
};

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

std::vector<float> all(seabass::domain::PcmSource &source)
{
    std::vector<float> out;
    std::vector<float> chunk(8192);
    for (;;) {
        const std::size_t got = source.read(chunk);
        if (got == 0) {
            break;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    return out;
}

// One file through both decoders: no error, the same rate, the same
// number of samples and every sample the same, within what
// decoder_comparison.hpp allows two FFmpeg versions.
void compare(const std::string &path, const std::string &label, double &qtMs, double &oursMs)
{
    using namespace seabass::tests;
    QElapsedTimer timer;
    timer.start();
    QtMultimediaPcmSource qt(path);
    const std::vector<float> expected = all(qt);
    qtMs += static_cast<double>(timer.nsecsElapsed()) / 1e6;
    timer.restart();
    FfmpegPcmSource ours(path);
    const std::vector<float> got = all(ours);
    oursMs += static_cast<double>(timer.nsecsElapsed()) / 1e6;
    check(qt.error().empty(), label + ": the app's decoder reads it: " + qt.error());
    check(ours.error().empty(), label + ": ours reads it: " + ours.error());
    check(ours.sampleRate() == qt.sampleRate(),
          label + ": sample rate " + std::to_string(ours.sampleRate()) + " against " + std::to_string(qt.sampleRate()));
    const int major = ffmpegMajor(FfmpegAudioReader::libraryVersion());
    const std::size_t tail = allowedShorterTail(path, major);
    check(lengthAccepted(got.size(), expected.size(), tail),
          label + ": " + std::to_string(got.size()) + " samples against " + std::to_string(expected.size())
              + (tail > 0 ? " (up to " + std::to_string(tail) + " fewer allowed: an AAC tail, libavcodec major "
                                + std::to_string(major) + ")"
                          : ""));
    const double tolerance = sampleTolerance(path);
    const auto [differing, worst] = compareSamples(got, expected, tolerance);
    check(differing == 0,
          label + ": " + std::to_string(differing) + " samples differ by more than " + shortNumber(tolerance)
              + ", the worst by " + shortNumber(worst));
    // No fixture is damaged audio: a packet left out would be a decoder
    // that reads a sound file wrongly.
    check(ours.damagedPackets() == 0, label + ": " + std::to_string(ours.damagedPackets()) + " packets refused as damaged");
    std::cout << label << ": " << got.size() << " samples at " << ours.sampleRate() << " Hz, " << differing
              << " differ (worst " << worst << "), damaged packets " << ours.damagedPackets() << "\n";
}

// A WAV of noise that the test writes, each channel its own: what the
// fixtures have little of. `format` 1 is integers of `bits` (8 unsigned,
// 16, 24, 32), 3 is 32-bit floats. The 32-bit ones matter most: such a
// sample does not fit a float, so a decoder that adds the channels
// before it rounds them gives, now and then, the float next to the one
// of a decoder that rounds first; the two must round alike.
bool writeNoiseWav(const QString &file, int format, int bits, int channels)
{
    const std::uint32_t frames = 22050;
    const std::uint32_t bytes = static_cast<std::uint32_t>(bits / 8);
    const std::uint32_t frameBytes = bytes * static_cast<std::uint32_t>(channels);
    QByteArray out;
    const auto put = [&out](std::uint32_t value, int count) {
        for (int i = 0; i < count; ++i) {
            out.append(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
    };
    out.append("RIFF");
    put(36 + frames * frameBytes, 4);
    out.append("WAVEfmt ");
    put(16, 4);
    put(static_cast<std::uint32_t>(format), 2);
    put(static_cast<std::uint32_t>(channels), 2);
    put(44100, 4);
    put(44100 * frameBytes, 4);
    put(frameBytes, 2);
    put(static_cast<std::uint32_t>(bits), 2);
    out.append("data");
    put(frames * frameBytes, 4);
    std::mt19937 rng(static_cast<unsigned>(11 + bits + 100 * channels + format));
    std::uniform_real_distribution<float> level(-0.9f, 0.9f);
    for (std::uint32_t i = 0; i < frames * static_cast<std::uint32_t>(channels); ++i) {
        if (format == 3) {
            const float value = level(rng);
            std::uint32_t raw = 0;
            std::memcpy(&raw, &value, sizeof raw);
            put(raw, 4);
        } else {
            put(static_cast<std::uint32_t>(rng()), static_cast<int>(bytes));
        }
    }
    QFile wav(file);
    return wav.open(QIODevice::WriteOnly) && wav.write(out) == out.size();
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: ffmpeg_pcm_source_test DIR...\n";
        return 2;
    }
    if (!QtMultimediaPcmSource::decodingAvailable()) {
        std::cerr << "FAILED: no audio decoding backend to compare with\n";
        return 1;
    }
    // The rules themselves, on numbers: a start shifted by one sample is
    // refused whatever the tolerance; the last bit is not; a tail of up to
    // an AAC frame is accepted only where allowed, and a longer decode
    // never.
    {
        using namespace seabass::tests;
        std::vector<float> ramp(2000);
        for (std::size_t s = 0; s < ramp.size(); ++s) {
            ramp[s] = std::sin(static_cast<double>(s) * 0.01);
        }
        std::vector<float> noisy = ramp;
        for (float &sample : noisy) {
            sample += 2e-8f;
        }
        const std::vector<float> shifted(ramp.begin() + 1, ramp.end());
        check(compareSamples(noisy, ramp, 1e-6).differing == 0, "the last bit is within the tolerance");
        check(compareSamples(noisy, ramp, 0.0).differing > 0, "and not within none");
        check(compareSamples(shifted, ramp, 1e-6).differing > 1900, "a start shifted by one sample is refused");
        check(compareSamples(shifted, ramp, 1e-6).worst > 1e-3, "by far more than the tolerance");
        check(lengthAccepted(66150, 66560, AacFrameSamples) && !lengthAccepted(66150, 66560, 0)
                  && !lengthAccepted(66560, 66150, AacFrameSamples) && !lengthAccepted(60000, 66560, AacFrameSamples),
              "a tail of up to one AAC frame is accepted where allowed, never a longer decode");
        check(allowedShorterTail("a.m4a", 63) == AacFrameSamples && allowedShorterTail("a.m4a", 61) == 0
                  && allowedShorterTail("a.mp3", 63) == 0 && sampleTolerance("a.flac") == 0.0
                  && sampleTolerance("a.ogg") == 1e-6 && ffmpegMajor("lavc 63.24.100") == 63 && ffmpegMajor("") == 0,
              "the tail only for .m4a on a libavformat newer than 7.1's; lossy formats alone get a tolerance");
    }
    int compared = 0;
    if (std::string(argv[1]) == "--files") {
        double qtMs = 0.0;
        double oursMs = 0.0;
        for (int i = 2; i < argc; ++i) {
            compare(argv[i], argv[i], qtMs, oursMs);
            ++compared;
        }
        std::cout << compared << " files, " << failures << " failed checks; the app's decoder " << qtMs / 1000.0
                  << " s, ours " << oursMs / 1000.0 << " s\n";
        return failures > 0 ? 1 : 0;
    }
    for (int i = 1; i < argc; ++i) {
        const QDir dir(QCoreApplication::arguments().at(i));
        const QStringList files =
            dir.entryList({"*.mp3", "*.flac", "*.wav", "*.m4a", "*.ogg", "*.aiff"}, QDir::Files, QDir::Name);
        check(!files.isEmpty(), std::string("audio files in ") + argv[i]);
        for (const QString &name : files) {
            double qtMs = 0.0;
            double oursMs = 0.0;
            compare(dir.filePath(name).toStdString(), name.toStdString(), qtMs, oursMs);
            ++compared;
        }
    }
    {
        QTemporaryDir scratch;
        check(scratch.isValid(), "a scratch folder for the WAVs");
        struct Kind
        {
            const char *name;
            int format;
            int bits;
            int channels;
        };
        for (const Kind &kind : {Kind{"noise-8-bit-stereo.wav", 1, 8, 2}, Kind{"noise-16-bit-stereo.wav", 1, 16, 2},
                                 Kind{"noise-24-bit-stereo.wav", 1, 24, 2}, Kind{"noise-32-bit-stereo.wav", 1, 32, 2},
                                 Kind{"noise-float-stereo.wav", 3, 32, 2}, Kind{"noise-16-bit-mono.wav", 1, 16, 1},
                                 Kind{"noise-16-bit-three-channels.wav", 1, 16, 3},
                                 Kind{"noise-32-bit-six-channels.wav", 1, 32, 6}}) {
            const QString wav = scratch.filePath(kind.name);
            check(writeNoiseWav(wav, kind.format, kind.bits, kind.channels), std::string(kind.name) + " is written");
            double qtMs = 0.0;
            double oursMs = 0.0;
            compare(wav.toStdString(), kind.name, qtMs, oursMs);
            ++compared;
        }
    }

    // A file that is not there, and one that is not audio.
    FfmpegPcmSource missing(std::string(argv[1]) + "/no-such-file.mp3");
    std::vector<float> chunk(64);
    check(!missing.error().empty() && missing.sampleRate() == 0 && missing.read(chunk) == 0, "a missing file is an error");
    check(QFile::exists(QCoreApplication::arguments().at(1) + "/README.md"), "the file that is not audio is there");
    FfmpegPcmSource notAudio(std::string(argv[1]) + "/README.md");
    check(!notAudio.error().empty() && notAudio.read(chunk) == 0, "a file that is not audio is an error");

    // What our FFmpeg prints must not reach stderr (issue #196): what it
    // still has to say at AV_LOG_ERROR goes to Seabass's own logging
    // category instead, as a warning (decode errors on damaged files are
    // ordinary, not critical), and anything below is dropped.
    //
    // Ours only. Qt Multimedia prints a stream dump ("Input #0, mp3, from
    // ...") of every file it opens through the FFmpeg its plugin loads.
    // Where that is the one linked here, our callback takes the dump too;
    // where it is another (a package with FFmpeg linked in, a distribution
    // with two FFmpegs), Qt's never passes through our libavutil. So Qt
    // decodes before the capture starts: it must not have put a log
    // callback of its own back over ours, which the messages below would
    // show on stderr.
    {
        std::string lameClick;
        for (int i = 1; i < argc; ++i) {
            const QString candidate = QDir(QCoreApplication::arguments().at(i)).filePath("click-D-lame-44100.mp3");
            if (QFile::exists(candidate)) {
                lameClick = candidate.toStdString();
            }
        }
        check(!lameClick.empty(), "the LAME click MP3 is among the fixture folders");
        {
            QtMultimediaPcmSource qt(lameClick);
            all(qt);
            check(qt.error().empty(), "the LAME click MP3 decodes through Qt Multimedia");
        }

        std::vector<CapturedMessage> ffmpegLogs;
        QTemporaryDir scratch;
        check(scratch.isValid(), "a scratch folder for the stderr capture");
        const QString capturePath = scratch.filePath("stderr.txt");
        capturedFfmpegLogs = &ffmpegLogs;
        const QtMessageHandler previousHandler = qInstallMessageHandler(&captureFfmpegCategory);
        StderrCapture capture(capturePath);
        const bool capturing = capture.active();
        // A LAME MP3 decoded to its end, a file that is not audio, and
        // one message of each level that matters, at the level FFmpeg
        // itself uses for a stream dump (info), a LAME MP3's timestamp
        // note (warning) and a decode error.
        FfmpegPcmSource ours(lameClick);
        all(ours);
        FfmpegPcmSource notAudio2(std::string(argv[1]) + "/README.md");
        notAudio2.read(chunk);
        av_log(nullptr, AV_LOG_INFO, "seabass ffmpeg below-error check, info\n");
        av_log(nullptr, AV_LOG_WARNING, "seabass ffmpeg below-error check, warning\n");
        av_log(nullptr, AV_LOG_ERROR, "seabass ffmpeg log routing check\n");
        capture.restore();
        qInstallMessageHandler(previousHandler);
        capturedFfmpegLogs = nullptr;

        check(capturing, "stderr is captured into a file");
        check(ours.error().empty(), "the LAME click MP3 decodes through ours");
        QFile captured(capturePath);
        check(captured.open(QIODevice::ReadOnly), "the captured stderr is read back");
        const std::string onStderr = captured.readAll().toStdString();
        captured.close();
        check(onStderr.empty(), "nothing of our FFmpeg's is on stderr: " + onStderr.substr(0, 400));
        bool routed = false;
        bool routedAsWarning = false;
        bool belowErrorDropped = true;
        for (const CapturedMessage &captured : ffmpegLogs) {
            if (captured.text.find("routing check") != std::string::npos) {
                routed = true;
                routedAsWarning = captured.type == QtWarningMsg;
            }
            if (captured.text.find("below-error check") != std::string::npos) {
                belowErrorDropped = false;
            }
        }
        check(routed, "FFmpeg's error-level log reaches the seabass.ffmpeg category, " + std::to_string(ffmpegLogs.size())
                          + " message(s) captured");
        check(routedAsWarning, "FFmpeg's error-level log comes out as a warning in the seabass.ffmpeg category");
        check(belowErrorDropped, "FFmpeg's below-error log is dropped, not routed to the seabass.ffmpeg category");
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) FAILED over " << compared << " files\n";
        return 1;
    }
    std::cout << "ffmpeg_pcm_source_test: " << compared << " files, all the same through both decoders\n";
    return 0;
}
