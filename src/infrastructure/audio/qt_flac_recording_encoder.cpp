// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/qt_flac_recording_encoder.hpp"

#include <QAudioBuffer>
#include <QAudioBufferInput>
#include <QAudioDecoder>
#include <QAudioFormat>
#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QMediaCaptureSession>
#include <QMediaFormat>
#include <QMediaRecorder>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <exception>
#include <optional>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

#ifdef SEABASS_HAVE_FFMPEG_DECODER
#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/ffmpeg_audio_reader.hpp"
#endif
#include "infrastructure/audio/flac_stream_info.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/audio/qt_decoder_start.hpp"
#include "infrastructure/audio/recording_file_steps.hpp"
#include "infrastructure/audio/wav_pcm_file.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::audio
{

namespace
{

namespace fs = std::filesystem;

// Frames handed to the recorder at a time, and compared at a time in the
// check: a third of a second at 48 kHz, 128 KB of 24 bit stereo.
constexpr std::uint64_t FramesPerPiece = 16384;
// How much of the progress the encoding is; the check is the rest.
constexpr double EncodingShare = application::RecordingEncodingShare;
// What the recorder may hold back of the end of the audio until it is
// stopped: FFmpeg's FLAC encoder takes blocks of about 105 ms, and the
// recorder reports its duration in whole milliseconds.
constexpr qint64 HeldBackTailMs = 250;
// How long a recorder that has all the audio may stay without reporting
// more of it before it is stopped anyway.
constexpr int QuietStopMs = 500;
// How often the event loop looks at the cancellation token, which is
// flipped from another thread.
constexpr int CancelPollMs = 50;
// The most the check reports: the whole job (1) is reported only once
// the FLAC has its name.
constexpr double LastCheckProgress = 0.999;

QString qtPath(const fs::path &path)
{
    return QString::fromStdString(pathToUtf8(path));
}

// What the recorder is given: 16 bit samples as they are, 24 bit ones in
// the top three bytes of a 32 bit sample (Qt has no 24 bit format), which
// is how FFmpeg's FLAC encoder takes them.
QAudioFormat recorderFormat(const WavLayout &wav)
{
    QAudioFormat format;
    format.setSampleRate(wav.sampleRate);
    format.setChannelCount(wav.channels);
    format.setSampleFormat(wav.bitsPerSample == 16 ? QAudioFormat::Int16 : QAudioFormat::Int32);
    return format;
}

void toRecorderSamples(const std::vector<std::byte> &wavBytes, const WavLayout &wav, QByteArray &out)
{
    if (wav.bitsPerSample == 16) {
        out = QByteArray(reinterpret_cast<const char *>(wavBytes.data()), static_cast<qsizetype>(wavBytes.size()));
        return;
    }
    const std::size_t samples = wavBytes.size() / 3;
    out = QByteArray(static_cast<qsizetype>(samples * 4), Qt::Uninitialized);
    char *to = out.data();
    const auto *from = reinterpret_cast<const char *>(wavBytes.data());
    for (std::size_t i = 0; i < samples; ++i) {
        to[4 * i] = 0;
        to[4 * i + 1] = from[3 * i];
        to[4 * i + 2] = from[3 * i + 1];
        to[4 * i + 3] = from[3 * i + 2];
    }
}

// A WAV sample on the scale of 32 bits, where samples of every width can
// be compared without losing a bit.
std::int32_t wavSample32(const std::byte *p, int bits)
{
    const auto b = [p](int i) { return std::to_integer<std::uint32_t>(p[i]); };
    if (bits == 16) {
        return static_cast<std::int32_t>((b(0) << 16) | (b(1) << 24));
    }
    return static_cast<std::int32_t>((b(0) << 8) | (b(1) << 16) | (b(2) << 24));
}

// The first sample of `buffer` that is not the WAV's at the same place,
// as an index into both; -1 when all are equal; nullopt when the buffer's
// format cannot be compared at full precision.
std::optional<qsizetype> firstDifference(const QAudioBuffer &buffer, const std::byte *wav, qsizetype samples, int bits)
{
    const int bytesPerSample = bits / 8;
    switch (buffer.format().sampleFormat()) {
    case QAudioFormat::Int16: {
        const qint16 *decoded = buffer.constData<qint16>();
        // The WAV's bytes are the decoded samples on a little endian host.
        if (bits == 16 && std::endian::native == std::endian::little
            && std::memcmp(decoded, wav, static_cast<std::size_t>(samples) * 2) == 0) {
            return -1;
        }
        for (qsizetype i = 0; i < samples; ++i) {
            const auto value = static_cast<std::int32_t>(static_cast<std::uint32_t>(decoded[i]) << 16);
            if (value != wavSample32(wav + i * bytesPerSample, bits)) {
                return i;
            }
        }
        return -1;
    }
    case QAudioFormat::Int32: {
        const qint32 *decoded = buffer.constData<qint32>();
        for (qsizetype i = 0; i < samples; ++i) {
            if (decoded[i] != wavSample32(wav + i * bytesPerSample, bits)) {
                return i;
            }
        }
        return -1;
    }
    case QAudioFormat::UInt8:
    case QAudioFormat::Float:
    case QAudioFormat::Unknown:
    case QAudioFormat::NSampleFormats:
        break;
    }
    return std::nullopt;
}

#ifdef SEABASS_HAVE_FFMPEG_DECODER
// The first of `samples` decoded integers (FfmpegAudioReader's, at the
// recording's bit depth) that is not the WAV's at the same place, as an
// index into both; -1 when all are equal; nullopt for a bit depth this
// does not compare. The WAV's sample is brought down to its own width,
// which loses nothing, and the decoded one is compared as it is: a value
// out of the width's range never equals one in it.
std::optional<qsizetype> firstIntegerDifference(const std::int32_t *decoded, const std::byte *wav, qsizetype samples,
                                                int bits)
{
    if (bits != 16 && bits != 24) {
        return std::nullopt;
    }
    const int bytesPerSample = bits / 8;
    const int shift = 32 - bits;
    for (qsizetype i = 0; i < samples; ++i) {
        // An arithmetic shift: the sign stays.
        if (decoded[i] != (wavSample32(wav + i * bytesPerSample, bits) >> shift)) {
            return i;
        }
    }
    return -1;
}
#endif

// Gives the proven file at `temp` the name `target`: flushed without being
// created, its size and STREAMINFO block compared with what was proven,
// renamed by a rename that never replaces, the target's size read again.
// The reasons are phrases for the caller to put in its own sentence.
application::RecordingPlaceResult placeProven(const fs::path &temp, const fs::path &target, std::uint64_t checkedSize,
                                              const std::array<std::uint8_t, 34> &checkedInfo,
                                              const QtFlacRecordingEncoder::TestHooks &hooks)
{
    application::RecordingPlaceResult result;
    const auto fail = [&result](const std::string &why) {
        result.placed = false;
        result.error = why;
        return result;
    };
    if (hooks.beforePlace) {
        hooks.beforePlace(pathToUtf8(temp));
    }
    // Opened without being created: a temporary file that went away after
    // the check is a failure, never an empty file under the target's name.
    std::uint64_t flushedSize = 0;
    try {
        flushedSize = flushExistingFile(temp);
    } catch (const std::exception &e) {
        return fail(std::string("the encoded file could not be flushed: ") + e.what());
    }
    // The file that was flushed is the one that was checked: its size and
    // its STREAMINFO block, with the MD5 of every sample. Not its audio
    // again: decoding or hashing a FLAC of a whole set once more costs the
    // person minutes on every keep, for a file changed in the moment
    // between the check and here by something else, which the size and the
    // MD5 already catch unless it rewrote the audio with other bytes of the
    // same length and left STREAMINFO alone.
    const std::optional<FlacStreamInfo> info = readFlacStreamInfo(temp);
    if (flushedSize != checkedSize || !info || info->raw != checkedInfo) {
        return fail("the encoded file changed after it was checked");
    }
    // Asked again for a plain answer: the encoding takes minutes. The
    // rename below refuses a file that appears after this look too.
    const std::string targetName = pathToUtf8(target.filename());
    if (somethingAt(target) != std::optional<bool>(false)) {
        return fail(targetName + " appeared while the recording was encoded, and is not replaced");
    }
    if (hooks.beforeRename) {
        hooks.beforeRename(pathToUtf8(temp));
    }
    const NoReplaceRename renamed = renameNoReplace(temp, target);
    if (renamed.status == NoReplaceRename::Status::TargetExists) {
        return fail(targetName + " appeared while the recording was encoded, and is not replaced");
    }
    if (renamed.status != NoReplaceRename::Status::Renamed) {
        return fail("the encoded file could not be given its name: " + renamed.error);
    }
    if (renamed.oldNameRemains) {
        // Given its name through a hard link whose old name could not be
        // removed: tried once more, and said when it stays.
        if (!removeSecondName(temp, target)) {
            result.leftBehind = pathToUtf8(temp);
            result.notes.push_back(targetName + " also has a second name that could not be removed (" + renamed.error
                                   + "): " + pathToUtf8(temp) + ". It is the same file and can be deleted.");
        }
    }
    try {
        fsyncDirectoryContaining(pathToUtf8(target));
    } catch (...) {
    }
    // What has the name now is the size that was checked. Something else
    // is left where it is: it may be another program's.
    if (fileSizeOf(target) != std::optional<std::uint64_t>(checkedSize)) {
        result.leftUnderTargetName = true;
        return fail(targetName + " does not have the size of the checked file after it was given its name; "
                                 "it was left as it is and does not count as saved");
    }
    result.placed = true;
    return result;
}

class EncodeJob
{
public:
    EncodeJob(const fs::path &wavPath, const fs::path &target, const application::RecordingEncodeOptions &options,
              int stallTimeoutMs, const QtFlacRecordingEncoder::TestHooks &hooks)
        : m_wavPath(wavPath)
        , m_target(target)
        , m_temp(uniqueTempBeside(target, RecordingEncodeTempSuffix))
        , m_options(options)
        , m_stallTimeoutMs(stallTimeoutMs)
        , m_hooks(hooks)
    {
        m_wavName = pathToUtf8(wavPath.filename());
    }

    application::RecordingEncodeResult run()
    {
        if (!prepare()) {
            return m_result;
        }
        bool done = false;
        try {
            done = encodeToTemp() && verifyTemp() && leaveUnplaced();
        } catch (const std::exception &e) {
            fail(e.what());
        } catch (...) {
            fail("unknown error");
        }
        if (!done) {
            discardTemp();
            if (m_cancelled) {
                application::RecordingEncodeResult cancelled;
                cancelled.cancelled = true;
                copyLayoutInto(cancelled);
                cancelled.leftBehind = m_result.leftBehind;
                return cancelled;
            }
            m_result.encoded = false;
            return m_result;
        }
        m_result.encoded = true;
        m_result.error.clear();
        return m_result;
    }

private:
    fs::path m_wavPath;
    fs::path m_target;
    fs::path m_temp;
    std::string m_wavName;
    application::RecordingEncodeOptions m_options;
    int m_stallTimeoutMs;
    QtFlacRecordingEncoder::TestHooks m_hooks;
    std::unique_ptr<WavPcmFile> m_wav;
    fs::file_time_type m_wavModified{};
    QByteArray m_wavMd5;
    // The file the check proved: its size and its STREAMINFO block (with
    // the MD5 of its samples), as read before it was decoded.
    std::uint64_t m_checkedSize = 0;
    FlacStreamInfo m_checkedInfo;
    application::RecordingEncodeResult m_result;
    bool m_cancelled = false;
    bool m_tempMayExist = false;
    double m_lastProgress = 0.0;

    void copyLayoutInto(application::RecordingEncodeResult &result) const
    {
        result.sampleRate = m_result.sampleRate;
        result.channels = m_result.channels;
        result.bitsPerSample = m_result.bitsPerSample;
        result.framesInWav = m_result.framesInWav;
        result.unfinished = m_result.unfinished;
        result.partialFrameBytesDropped = m_result.partialFrameBytesDropped;
        result.framesDeclared = m_result.framesDeclared;
        result.bytesMissing = m_result.bytesMissing;
        result.declaredUnusable = m_result.declaredUnusable;
    }

    void report(double fraction)
    {
        fraction = std::clamp(fraction, m_lastProgress, 1.0);
        m_lastProgress = fraction;
        if (m_options.progress) {
            m_options.progress(fraction);
        }
    }

    bool refuse(const std::string &why)
    {
        m_result.error = m_wavName + " cannot be encoded: " + why;
        return false;
    }

    bool fail(const std::string &why)
    {
        if (m_result.error.empty()) {
            m_result.error = m_wavName + " was not encoded: " + why;
        }
        return false;
    }

    // Everything that can be known before the recorder is started.
    bool prepare()
    {
        if (QCoreApplication::instance() == nullptr) {
            return refuse("there is no QCoreApplication, and the encoder needs an event loop");
        }
        std::error_code ec;
        m_wavModified = seabass::infrastructure::lastWriteTime(longPathSafe(m_wavPath), ec);
        if (ec) {
            return refuse("it could not be read");
        }
        // One reading for the encoding and for the check: the same object
        // reads the frames for both, so the FLAC is compared with exactly
        // the frames that were encoded, and STREAMINFO's total must be
        // their number.
        m_wav = std::make_unique<WavPcmFile>(
            m_wavPath, m_options.keepUnfinished ? WavReading::ToEndOfFile : WavReading::AsDeclared);
        if (const std::optional<WavUnfinished> &unfinished = m_wav->unfinished()) {
            m_result.unfinished = true;
            m_result.framesInWav = unfinished->framesHeld;
            m_result.partialFrameBytesDropped = unfinished->partialFrameBytes;
            if (unfinished->kind != WavUnfinished::Kind::NoSize) {
                m_result.framesDeclared = unfinished->framesDeclared;
                m_result.bytesMissing = unfinished->bytesMissing;
                m_result.declaredUnusable = !unfinished->declaredUsable;
            }
            // The format is known: a refusal for it can say how long.
            m_result.sampleRate = m_wav->layout().sampleRate;
            m_result.channels = m_wav->layout().channels;
            m_result.bitsPerSample = m_wav->layout().bitsPerSample;
        }
        if (!m_wav->isOpen()) {
            return refuse(m_wav->error());
        }
        const WavLayout &layout = m_wav->layout();
        m_result.sampleRate = layout.sampleRate;
        m_result.channels = layout.channels;
        m_result.bitsPerSample = layout.bitsPerSample;
        m_result.framesInWav = layout.frames;

        const std::string targetName = pathToUtf8(m_target.filename());
        const std::string tempName = pathToUtf8(m_temp.filename());
        // The recording is only ever read: neither the FLAC nor the
        // temporary file may be it, under any spelling of its name. A
        // question the filesystem cannot answer is refused with its
        // reason, never taken as an answer.
        std::error_code lookedAt;
        const std::optional<bool> targetIsWav = sameFile(m_target, m_wavPath, &lookedAt);
        if (!targetIsWav) {
            return refuse(lookError(targetName, lookedAt));
        }
        const std::optional<bool> tempIsWav = sameFile(m_temp, m_wavPath, &lookedAt);
        if (!tempIsWav) {
            return refuse(lookedAt == std::errc::filename_too_long
                              ? "the temporary name " + tempName + " beside " + targetName
                                  + " is too long for this drive. Make the name shorter"
                              : lookError(tempName, lookedAt));
        }
        if (*targetIsWav || *tempIsWav) {
            return refuse(targetName + " would be the recording itself");
        }
#if defined(_WIN32)
        // The recorder and the decoder are handed the temporary file's
        // path as it is, and fail on one past MAX_PATH only after the
        // recording was read: refused before.
        if (const std::string why = mediaPathProblem(m_temp); !why.empty()) {
            return refuse(why);
        }
#endif
        const std::optional<bool> there = somethingAt(m_target, &lookedAt);
        if (!there) {
            return refuse(lookError(targetName, lookedAt));
        }
        if (*there) {
            return refuse(targetName + " exists already, and is not replaced");
        }
        const fs::path folder = m_target.parent_path();
        if (!fs::is_directory(longPathSafe(folder), ec)) {
            return refuse("the folder " + pathToUtf8(folder) + " cannot be written to: it is not a folder");
        }
        // The temporary name is this job's own, so nothing is there; a
        // leftover of an earlier run has another name and stays for a
        // scan that tidies them.
        if (somethingAt(m_temp) != std::optional<bool>(false)) {
            return refuse("something is in the way of its temporary file " + pathToUtf8(m_temp.filename()));
        }
        if (QMediaFormat(QMediaFormat::FLAC).isSupported(QMediaFormat::Encode) == false) {
            return refuse("this system's Qt Multimedia cannot encode FLAC");
        }
        return true;
    }

    // Bounded waiting: runs `loop` until it is quit, with a stall timer
    // the caller restarts on every sign of progress and a poll of the
    // cancellation token.
    struct Waiter
    {
        QEventLoop loop;
        QTimer stall;
        QTimer cancelPoll;
        bool stalled = false;
        bool cancelled = false;
        bool done = false;

        Waiter(int stallTimeoutMs, const application::CancellationToken &cancel)
        {
            stall.setSingleShot(true);
            stall.setInterval(stallTimeoutMs);
            QObject::connect(&stall, &QTimer::timeout, &loop, [this]() {
                stalled = true;
                finish();
            });
            cancelPoll.setInterval(CancelPollMs);
            QObject::connect(&cancelPoll, &QTimer::timeout, &loop, [this, cancel]() {
                if (cancel.cancelled()) {
                    cancelled = true;
                    finish();
                }
            });
        }

        void alive()
        {
            if (!done) {
                stall.start();
            }
        }

        // Also before run(): a signal may come straight out of the call
        // that started the work, and then the loop is not entered at all.
        // The timers stop here, so that a finished waiter cannot fire
        // inside the next one's loop.
        void finish()
        {
            done = true;
            stall.stop();
            cancelPoll.stop();
            loop.quit();
        }

        void run()
        {
            if (done) {
                return;
            }
            stall.start();
            cancelPoll.start();
            loop.exec();
            stall.stop();
            cancelPoll.stop();
        }
    };

    bool encodeToTemp()
    {
        const WavLayout &layout = m_wav->layout();
        const QAudioFormat format = recorderFormat(layout);
        QMediaCaptureSession session;
        QAudioBufferInput input(format);
        QMediaRecorder recorder;
        session.setAudioBufferInput(&input);
        session.setRecorder(&recorder);
        QMediaFormat mediaFormat(QMediaFormat::FLAC);
        mediaFormat.setAudioCodec(QMediaFormat::AudioCodec::FLAC);
        recorder.setMediaFormat(mediaFormat);
        recorder.setAudioSampleRate(layout.sampleRate);
        recorder.setAudioChannelCount(layout.channels);
        recorder.setOutputLocation(QUrl::fromLocalFile(qtPath(m_temp)));
        // Without it the recorder took no buffer at all (the spike).
        recorder.setAutoStop(true);

        Waiter waiter(m_stallTimeoutMs, m_options.cancel);
        std::string error;
        QCryptographicHash md5(QCryptographicHash::Md5);
        std::vector<std::byte> wavBytes;
        QByteArray pending;
        std::uint64_t pendingFirst = 0;
        std::uint64_t nextFrame = 0;
        bool allSent = false;
        bool stopAsked = false;
        // The recorder's duration once the whole WAV is in, in its unit,
        // less the tail it holds back: the encoder takes whole blocks, and
        // the last, shorter one is encoded only when the recorder stops.
        const qint64 expectedMs = static_cast<qint64>(layout.frames * 1000 / static_cast<std::uint64_t>(layout.sampleRate));
        const qint64 stopAtMs = expectedMs - HeldBackTailMs;

        // A recording shorter than the tail, or a recorder that reports
        // no duration: stopped once it has been quiet for a while.
        QTimer quiet;
        quiet.setSingleShot(true);
        quiet.setInterval(QuietStopMs);
        const auto stop = [&]() {
            if (!stopAsked) {
                stopAsked = true;
                quiet.stop();
                recorder.stop();
            }
        };
        QObject::connect(&quiet, &QTimer::timeout, &waiter.loop, stop);
        const auto stopWhenDone = [&]() {
            // The recorder did not stop by itself at the end (the spike),
            // so it is told to once it has encoded all but the tail. Not
            // before it has encoded anything: stopped that early, it wrote
            // no file at all. Had the stop lost anything, the check finds
            // it.
            if (!allSent || stopAsked) {
                return;
            }
            if (recorder.duration() > 0 && recorder.duration() >= stopAtMs) {
                stop();
            } else {
                quiet.start();
            }
        };
        const auto pump = [&]() {
            if (waiter.done || allSent) {
                return;
            }
            try {
                for (;;) {
                    if (m_options.cancel.cancelled()) {
                        waiter.cancelled = true;
                        waiter.finish();
                        return;
                    }
                    if (pending.isEmpty()) {
                        if (nextFrame >= layout.frames) {
                            allSent = true;
                            // The empty buffer is the end of the stream
                            // to a recorder that stops by itself.
                            input.sendAudioBuffer(QAudioBuffer());
                            stopWhenDone();
                            return;
                        }
                        const std::uint64_t frames = std::min(FramesPerPiece, layout.frames - nextFrame);
                        wavBytes.resize(static_cast<std::size_t>(frames) * static_cast<std::size_t>(layout.blockAlign));
                        m_wav->readFrames(nextFrame, wavBytes);
                        md5.addData(QByteArrayView(reinterpret_cast<const char *>(wavBytes.data()),
                                                   static_cast<qsizetype>(wavBytes.size())));
                        toRecorderSamples(wavBytes, layout, pending);
                        pendingFirst = nextFrame;
                        nextFrame += frames;
                    }
                    const qint64 startUs = static_cast<qint64>(pendingFirst * 1000000
                                                               / static_cast<std::uint64_t>(layout.sampleRate));
                    // Refused while the recorder's queue is full: kept,
                    // and sent again when it says it is ready.
                    if (!input.sendAudioBuffer(QAudioBuffer(pending, format, startUs))) {
                        return;
                    }
                    pending.clear();
                    waiter.alive();
                    report(EncodingShare * static_cast<double>(nextFrame) / static_cast<double>(layout.frames));
                }
            } catch (const std::exception &e) {
                error = std::string("the WAV could not be read: ") + e.what();
                waiter.finish();
            }
        };

        QObject::connect(&input, &QAudioBufferInput::readyToSendAudioBuffer, &waiter.loop, pump);
        QObject::connect(&recorder, &QMediaRecorder::durationChanged, &waiter.loop, [&](qint64) {
            waiter.alive();
            stopWhenDone();
        });
        QObject::connect(&recorder, &QMediaRecorder::errorOccurred, &waiter.loop,
                         [&](QMediaRecorder::Error, const QString &message) {
                             if (error.empty()) {
                                 error = "the encoder failed: " + message.toStdString();
                             }
                             waiter.finish();
                         });
        QObject::connect(&recorder, &QMediaRecorder::recorderStateChanged, &waiter.loop,
                         [&](QMediaRecorder::RecorderState state) {
                             waiter.alive();
                             if (state == QMediaRecorder::StoppedState) {
                                 waiter.finish();
                             }
                         });

        m_tempMayExist = true;
        recorder.record();
        if (recorder.error() != QMediaRecorder::NoError && error.empty()) {
            error = "the encoder failed: " + recorder.errorString().toStdString();
            waiter.finish();
        }
        // A recorder that never says it is ready is given the first
        // buffer anyway; it refuses what it cannot take.
        QTimer::singleShot(0, &waiter.loop, pump);
        waiter.run();

        const bool stoppedByItself = recorder.recorderState() == QMediaRecorder::StoppedState;
        if (!stoppedByItself) {
            // Whatever ended the wait, the recorder lets go of the file
            // before it is looked at or taken away.
            Waiter stopping(m_stallTimeoutMs, application::CancellationToken::none());
            QObject::connect(&recorder, &QMediaRecorder::recorderStateChanged, &stopping.loop,
                             [&](QMediaRecorder::RecorderState state) {
                                 if (state == QMediaRecorder::StoppedState) {
                                     stopping.finish();
                                 }
                             });
            recorder.stop();
            if (recorder.recorderState() != QMediaRecorder::StoppedState) {
                stopping.run();
            }
            if (stopping.stalled && error.empty()) {
                error = "the encoder did not stop within " + std::to_string(m_stallTimeoutMs) + " ms";
            }
        }
        if (waiter.cancelled) {
            m_cancelled = true;
            return false;
        }
        if (!error.empty()) {
            return fail(error);
        }
        if (waiter.stalled) {
            return fail("the encoder gave no sign of progress for " + std::to_string(m_stallTimeoutMs) + " ms");
        }
        if (recorder.error() != QMediaRecorder::NoError) {
            return fail("the encoder failed: " + recorder.errorString().toStdString());
        }
        if (!allSent) {
            return fail("the encoder stopped before it was given the whole recording");
        }
        const QString actual = recorder.actualLocation().toLocalFile();
        if (!actual.isEmpty()) {
            // Compared as files: another spelling of the same path (a UNC
            // path, "..") is the temporary file all the same.
            const fs::path actualPath = pathFromUtf8(actual.toStdString());
            const std::optional<bool> tempThere = somethingAt(m_temp);
            std::error_code ec;
            const bool same = tempThere == std::optional<bool>(true)
                && fs::equivalent(longPathSafe(actualPath), longPathSafe(m_temp), ec) && !ec;
            if (!same) {
                // The recorder wrote somewhere else. That file is its own
                // and goes as well, unless it is a file that was there
                // before: the recording or the target.
                if (fs::symlink_status(longPathSafe(actualPath), ec).type() == fs::file_type::regular
                    && sameFile(actualPath, m_wavPath) == std::optional<bool>(false)
                    && sameFile(actualPath, m_target) == std::optional<bool>(false)) {
                    fs::remove(longPathSafe(actualPath), ec);
                }
                return fail("the encoder wrote to " + actual.toStdString() + " and not where it was asked to");
            }
        }
        m_wavMd5 = md5.result();
        return true;
    }

    // Decodes the temporary file and compares it with the WAV, sample for
    // sample, every channel, and the number of frames.
    bool verifyTemp()
    {
        if (m_hooks.beforeCheck) {
            m_hooks.beforeCheck(pathToUtf8(m_temp));
        }
        const WavLayout &layout = m_wav->layout();
        const std::optional<std::uint64_t> size = fileSizeOf(m_temp);
        const std::optional<FlacStreamInfo> info = readFlacStreamInfo(m_temp);
        if (!info || !size) {
            return fail("what the encoder wrote is not a FLAC file");
        }
        m_checkedSize = *size;
        m_checkedInfo = *info;
        if (info->sampleRate != layout.sampleRate || info->channels != layout.channels
            || info->bitsPerSample != layout.bitsPerSample) {
            return fail("the encoder wrote " + std::to_string(info->bitsPerSample) + " bit, "
                        + std::to_string(info->channels) + " channel audio at " + std::to_string(info->sampleRate)
                        + " Hz, not the recording's " + std::to_string(layout.bitsPerSample) + " bit, "
                        + std::to_string(layout.channels) + " channel audio at " + std::to_string(layout.sampleRate)
                        + " Hz");
        }
        // The frames read: for a recording the player did not finish, the
        // whole frames the file holds, which is what was kept.
        if (info->totalFrames != layout.frames) {
            return fail("the encoded file says it holds " + std::to_string(info->totalFrames) + " frames, the WAV holds "
                        + std::to_string(layout.frames));
        }
        // The FLAC's own MD5 is of the samples as the WAV stores them.
        // Zero is an encoder that did not compute it; the decoding below
        // is the proof either way.
        const bool md5Given = std::any_of(info->md5.begin(), info->md5.end(), [](std::uint8_t b) { return b != 0; });
        if (md5Given
            && (m_wavMd5.size() != 16 || std::memcmp(m_wavMd5.constData(), info->md5.data(), 16) != 0)) {
            return fail("the encoded file's MD5 is not that of the recording's samples");
        }

        // One attempt at decoding the file, with state of its own: an
        // attempt that gave nothing is started again from the beginning
        // (qt_decoder_start.hpp), and by then it has verified nothing that
        // could carry over.
        struct Check
        {
            bool unsupported = false;
            std::string error;
            std::uint64_t verified = 0;
            bool finished = false;
            bool stalled = false;
            bool cancelled = false;
            bool gaveNothing = false;
        };
        const auto checkOnce = [&](const decoder_start::Attempt &attempt) {
            Check check;
            QAudioDecoder decoder;
            if (!decoder.isSupported()) {
                check.unsupported = true;
                return check;
            }
            decoder.setSource(QUrl::fromLocalFile(qtPath(m_temp)));
            // A waiter of the attempt's own: the watch quits its loop
            // without finishing it, and the next attempt starts its
            // stall timer and its cancel poll afresh.
            Waiter waiter(m_stallTimeoutMs, m_options.cancel);
            decoder_start::FirstSampleWatch watch(attempt, waiter.loop, m_stallTimeoutMs);
            std::string &error = check.error;
            std::uint64_t &verified = check.verified;
            std::vector<std::byte> wavBytes;
            const int channels = layout.channels;

            const auto take = [&]() {
                try {
                    while (error.empty() && decoder.bufferAvailable()) {
                        const QAudioBuffer buffer = decoder.read();
                        if (!buffer.isValid()) {
                            continue;
                        }
                        const QAudioFormat format = buffer.format();
                        if (format.sampleRate() != layout.sampleRate || format.channelCount() != channels) {
                            error = "the encoded file decodes to another sample rate or channel count";
                            break;
                        }
                        const auto frames = static_cast<std::uint64_t>(buffer.frameCount());
                        if (verified + frames > layout.frames) {
                            error = "the encoded file holds more audio than the recording";
                            break;
                        }
                        wavBytes.resize(static_cast<std::size_t>(frames)
                                        * static_cast<std::size_t>(layout.blockAlign));
                        m_wav->readFrames(verified, wavBytes);
                        const auto samples = static_cast<qsizetype>(frames) * channels;
                        const std::optional<qsizetype> differs
                            = firstDifference(buffer, wavBytes.data(), samples, layout.bitsPerSample);
                        if (!differs) {
                            error = "the encoded file decodes to samples that cannot be compared at full precision";
                        } else if (*differs >= 0) {
                            const std::uint64_t frame = verified + static_cast<std::uint64_t>(*differs / channels);
                            error = "the encoded file differs from the recording at frame " + std::to_string(frame)
                                + ", channel " + std::to_string(*differs % channels + 1);
                        }
                        if (!error.empty()) {
                            break;
                        }
                        verified += frames;
                        waiter.alive();
                        // Short of 1 until the FLAC has its name: 1 is the
                        // end of the whole job.
                        report(std::min(LastCheckProgress,
                                        EncodingShare
                                            + (1.0 - EncodingShare) * static_cast<double>(verified)
                                                / static_cast<double>(layout.frames)));
                        if (m_options.cancel.cancelled()) {
                            waiter.cancelled = true;
                            break;
                        }
                    }
                } catch (const std::exception &e) {
                    error = std::string("the WAV could not be read again: ") + e.what();
                }
                if (!error.empty() || waiter.cancelled) {
                    decoder.stop();
                    waiter.finish();
                }
            };
            // Every handler asks the watch first: a buffer that comes
            // after it gave the attempt up is not compared.
            QObject::connect(&decoder, &QAudioDecoder::bufferReady, &waiter.loop, [&]() {
                if (!watch.heard()) {
                    return;
                }
                take();
            });
            QObject::connect(&decoder, &QAudioDecoder::finished, &waiter.loop, [&]() {
                if (!watch.heard()) {
                    return;
                }
                take();
                check.finished = true;
                waiter.finish();
            });
            QObject::connect(&decoder, QOverload<QAudioDecoder::Error>::of(&QAudioDecoder::error), &waiter.loop,
                             [&](QAudioDecoder::Error) {
                                 if (!watch.heard()) {
                                     return;
                                 }
                                 if (error.empty()) {
                                     error = "the encoded file could not be decoded: "
                                         + decoder.errorString().toStdString();
                                 }
                                 waiter.finish();
                             });
            // A silenced attempt is a test's: the decoder is not started,
            // which is how the fault looks from outside.
            if (!attempt.silenced) {
                decoder.start();
                if (decoder.error() != QAudioDecoder::NoError && error.empty()) {
                    error = "the encoded file could not be decoded: " + decoder.errorString().toStdString();
                    waiter.finish();
                }
            }
            waiter.run();
            // Stopped here, and gone with this scope, before another
            // attempt starts a decoder of its own.
            decoder.stop();
            check.stalled = waiter.stalled;
            check.cancelled = waiter.cancelled;
            // A cancel is a cancel, whatever the attempt gave.
            check.gaveNothing = watch.gaveNothing() && !check.cancelled;
            return check;
        };

#ifdef SEABASS_HAVE_FFMPEG_DECODER
        // The check through the decoder on FFmpeg's libraries
        // (ffmpeg_audio_reader.hpp), where this build has it: it reads in
        // this thread, so there is no start to race with and nothing to
        // start again (ticket 154), and it hands over the decoder's own
        // integers, so every bit is compared and no float is in the way.
        //
        // No event loop either: the cancel and the stall timeout are
        // asked by the reader while it reads (its `interrupted`), and the
        // cancel again between frames. The stall timeout bounds the
        // opening and each frame, as the Qt path's timer bounds the wait
        // for each buffer. libavformat asks between its reads of the file,
        // not during one: a read the system itself never comes back from
        // waits as long as the system does (ffmpeg_pcm_source.hpp).
        const auto checkThroughReader = [&]() {
            using Clock = std::chrono::steady_clock;
            Check check;
            const application::CancellationToken cancel = m_options.cancel;
            const auto stallTimeout = std::chrono::milliseconds(m_stallTimeoutMs);
            Clock::time_point callStarted = Clock::now();
            // Once it has said stop, it says stop to every read after.
            const auto interrupted = [&]() {
                if (m_hooks.duringCheckRead) {
                    m_hooks.duringCheckRead();
                }
                if (!check.cancelled && cancel.cancelled()) {
                    check.cancelled = true;
                }
                if (!check.cancelled && !check.stalled && Clock::now() - callStarted >= stallTimeout) {
                    check.stalled = true;
                }
                return check.cancelled || check.stalled;
            };
            // What the reader said when it gave nothing: a cancel or a
            // stall is that, and not its error, which then only says that
            // the read was interrupted.
            const auto readerEnded = [&](const FfmpegAudioReader &reader) {
                if (check.cancelled || check.stalled) {
                    return;
                }
                if (!reader.error().empty()) {
                    check.error = "the encoded file could not be decoded: " + reader.error();
                }
            };
            const auto damaged = [&](const FfmpegAudioReader &reader) {
                const int packets = reader.damagedPackets();
                if (packets <= 0) {
                    return false;
                }
                check.error = "the encoded file is damaged: the decoder left out " + std::to_string(packets)
                    + (packets == 1 ? " packet" : " packets") + " it could not decode";
                return true;
            };

            FfmpegAudioReader reader(pathToUtf8(m_temp), interrupted);
            if (!reader.error().empty()) {
                readerEnded(reader);
                return check;
            }
            std::uint64_t &verified = check.verified;
            std::vector<std::byte> wavBytes;
            const int channels = layout.channels;
            // Each failure said for what failed: the decoding of the FLAC,
            // or the reading of the WAV. Anything else goes to run().
            {
                for (;;) {
                    if (cancel.cancelled()) {
                        check.cancelled = true;
                        break;
                    }
                    callStarted = Clock::now();
                    std::optional<FfmpegAudioReader::IntegerChunk> chunk;
                    try {
                        chunk = reader.nextIntegers();
                    } catch (const std::exception &e) {
                        check.error = std::string("the encoded file could not be decoded: ") + e.what();
                        break;
                    }
                    if (check.cancelled || check.stalled) {
                        break;
                    }
                    // Before anything else: after a packet that was left
                    // out, the audio is not where it is in the file, and
                    // that is what is wrong with it.
                    if (damaged(reader)) {
                        break;
                    }
                    if (!chunk) {
                        readerEnded(reader);
                        check.finished = check.error.empty() && !check.cancelled && !check.stalled;
                        break;
                    }
                    if (chunk->sampleRate != layout.sampleRate || chunk->channels != channels) {
                        check.error = "the encoded file decodes to another sample rate or channel count";
                        break;
                    }
                    // A defence: FFmpeg's FLAC decoder hands out every frame
                    // at the stream's depth, which STREAMINFO has said is
                    // the recording's, and refuses a frame that declares
                    // another ("switching bps mid-stream is not supported"),
                    // which comes here as a damaged packet. Not reached
                    // through it (recording_encoder_test, depth-in-frames).
                    if (chunk->bitsPerSample != layout.bitsPerSample) {
                        check.error = "the encoded file decodes to " + std::to_string(chunk->bitsPerSample)
                            + " bit samples, not the recording's " + std::to_string(layout.bitsPerSample) + " bit";
                        break;
                    }
                    const auto frames = static_cast<std::uint64_t>(chunk->frames);
                    if (verified + frames > layout.frames) {
                        check.error = "the encoded file holds more audio than the recording";
                        break;
                    }
                    wavBytes.resize(static_cast<std::size_t>(frames) * static_cast<std::size_t>(layout.blockAlign));
                    try {
                        m_wav->readFrames(verified, wavBytes);
                    } catch (const std::exception &e) {
                        check.error = std::string("the WAV could not be read again: ") + e.what();
                        break;
                    }
                    const auto samples = static_cast<qsizetype>(frames) * channels;
                    const std::optional<qsizetype> differs
                        = firstIntegerDifference(chunk->samples, wavBytes.data(), samples, layout.bitsPerSample);
                    // A defence too: the recording is 16 or 24 bit (the WAV
                    // reader refuses others) and the depth was compared just
                    // above, so this is not reached.
                    if (!differs) {
                        check.error = "the encoded file decodes to samples that cannot be compared at full precision";
                        break;
                    }
                    if (*differs >= 0) {
                        const std::uint64_t frame = verified + static_cast<std::uint64_t>(*differs / channels);
                        check.error = "the encoded file differs from the recording at frame " + std::to_string(frame)
                            + ", channel " + std::to_string(*differs % channels + 1);
                        break;
                    }
                    verified += frames;
                    // Short of 1 until the FLAC has its name: 1 is the end
                    // of the whole job.
                    report(std::min(LastCheckProgress,
                                    EncodingShare
                                        + (1.0 - EncodingShare) * static_cast<double>(verified)
                                            / static_cast<double>(layout.frames)));
                }
            }
            // A cancel is a cancel, whatever else came with it.
            if (check.cancelled) {
                check.error.clear();
            }
            return check;
        };
#endif

        Check check;
#ifdef SEABASS_HAVE_FFMPEG_DECODER
        if (ownDecoderInUse()) {
            check = checkThroughReader();
        } else
#endif
        {
            decoder_start::run(pathToUtf8(m_temp), [&](const decoder_start::Attempt &attempt) {
                check = checkOnce(attempt);
                return check.gaveNothing;
            });
        }
        const std::uint64_t verified = check.verified;
        m_result.framesVerified = verified;

        if (check.unsupported) {
            return fail("there is no audio decoder to check the encoded file with");
        }
        if (check.cancelled) {
            m_cancelled = true;
            return false;
        }
        if (!check.error.empty()) {
            return fail(check.error);
        }
        // Also where every attempt gave nothing: the last one has no wait
        // of its own, so it ends here, at the stall timeout.
        if (check.stalled) {
            return fail("the check of the encoded file gave no sign of progress for "
                        + std::to_string(m_stallTimeoutMs) + " ms");
        }
        if (!check.finished || verified != layout.frames) {
            return fail("the encoded file holds " + std::to_string(verified) + " frames of the recording's "
                        + std::to_string(layout.frames));
        }
        // The WAV as it is now: one written to meanwhile is not the
        // recording that was compared.
        std::error_code ec;
        const fs::file_time_type modifiedNow = seabass::infrastructure::lastWriteTime(longPathSafe(m_wavPath), ec);
        if (ec || modifiedNow != m_wavModified) {
            return fail("the WAV changed while it was encoded");
        }
        return true;
    }

    // The proven file stays under its temporary name, and is the caller's
    // from here on.
    bool leaveUnplaced()
    {
        if (m_options.cancel.cancelled()) {
            m_cancelled = true;
            return false;
        }
        m_result.unplaced.path = pathToUtf8(m_temp);
        m_result.unplaced.size = m_checkedSize;
        m_result.unplaced.streamInfo = m_checkedInfo.raw;
        m_tempMayExist = false;
        return true;
    }

    // Takes the temporary file away again. What is still there afterwards,
    // or might be, is said in the result (leftBehind): a file that could
    // not be removed, something else under its name, or a name the
    // filesystem would not answer for.
    void discardTemp()
    {
        if (!m_tempMayExist) {
            return;
        }
        m_tempMayExist = false;
        const std::string tempPath = pathToUtf8(m_temp);
        const std::optional<bool> isWav = sameFile(m_temp, m_wavPath);
        if (isWav == std::optional<bool>(true)) {
            return;  // never: prepare() refused that; the recording is never removed
        }
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(m_temp), ec);
        if (status.type() == fs::file_type::not_found) {
            return;
        }
        if (!isWav || ec || status.type() != fs::file_type::regular) {
            m_result.leftBehind = tempPath;
            return;
        }
        if (!fs::remove(longPathSafe(m_temp), ec) || ec) {
            m_result.leftBehind = tempPath;
        }
    }
};

}  // namespace

application::RecordingPlaceResult QtFlacRecordingEncoder::placeVerified(const application::VerifiedFlac &file,
                                                                        const std::string &flacPath)
{
    application::RecordingPlaceResult result;
    try {
        const fs::path temp = fs::absolute(pathFromUtf8(file.path));
        const fs::path target = fs::absolute(pathFromUtf8(flacPath));
        result = placeProven(temp, target, file.size, file.streamInfo, m_hooks);
    } catch (const std::exception &e) {
        result = {};
        result.error = e.what();
    } catch (...) {
        result = {};
        result.error = "unknown error";
    }
    if (!result.placed) {
        result.error = "the FLAC was not given its name: " + result.error;
    }
    return result;
}

QtFlacRecordingEncoder::QtFlacRecordingEncoder(int stallTimeoutMs)
    : m_stallTimeoutMs(stallTimeoutMs)
{
}

bool QtFlacRecordingEncoder::encodingAvailable()
{
    if (QCoreApplication::instance() == nullptr) {
        return false;
    }
    const bool encodes = QMediaFormat(QMediaFormat::FLAC).isSupported(QMediaFormat::Encode);
#ifdef SEABASS_HAVE_FFMPEG_DECODER
    // The check decodes through the decoder on FFmpeg's libraries, which
    // needs nothing of Qt Multimedia: no QAudioDecoder is made where it is
    // the one in use, not even to ask (ticket 154).
    if (ownDecoderInUse()) {
        return encodes;
    }
#endif
    QAudioDecoder decoder;
    return encodes && decoder.isSupported();
}

application::RecordingEncodeResult QtFlacRecordingEncoder::encode(const std::string &wavPath, const std::string &flacPath,
                                                                  const application::RecordingEncodeOptions &options)
{
    try {
        // Absolute: the recorder takes a URL, and a relative one is nowhere.
        EncodeJob job(fs::absolute(pathFromUtf8(wavPath)), fs::absolute(pathFromUtf8(flacPath)), options,
                      m_stallTimeoutMs, m_hooks);
        return job.run();
    } catch (const std::exception &e) {
        application::RecordingEncodeResult result;
        result.error = std::string("the recording was not encoded: ") + e.what();
        return result;
    } catch (...) {
        application::RecordingEncodeResult result;
        result.error = "the recording was not encoded";
        return result;
    }
}

}  // namespace seabass::infrastructure::audio
