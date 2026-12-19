// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>

#include "application/ports/recording_encoder.hpp"
#include "infrastructure/audio/recording_temp_names.hpp"

namespace seabass::infrastructure::audio
{

// The file a FLAC is written to before it is proven is named
// "<target's name>.<16 hex digits>.seabass-encode-tmp"
// (RecordingEncodeTempSuffix), a name of each job's own
// (uniqueTempBeside()), so that two jobs never write or remove each
// other's file. The recorder is given the FLAC format explicitly and
// writes under this name as it is (measured with Qt 6.11 and FFmpeg 6.1:
// no extension added; the actual location is compared all the same). The
// encoder removes only its own; a leftover of a job that was killed is
// swept by a later job (LocalKeepRecordingFiles::sweepLeftovers()).

// RecordingEncoder through Qt Multimedia: the WAV's samples go into a
// QMediaRecorder through a QAudioBufferInput (the FFmpeg backend's FLAC
// encoder, no other library), and come back out of a decoder for the
// check: FfmpegAudioReader's integers where the build has it and
// ownDecoderInUse() says so (one thread, the caller's, so none of
// QAudioDecoder's start race, ticket 154), a QAudioDecoder otherwise.
// Either way every bit of every sample is compared, and a decoder that
// cannot hand the samples over at full precision fails the check. Through
// FfmpegAudioReader a packet it left out as damaged fails it too.
//
// Piece by piece both ways: the WAV is read a piece at a time as the
// recorder takes it, and the check decodes the FLAC a buffer at a time and
// compares each with the same frames read again from the WAV, so a
// recording of hours is never in memory.
//
// Needs a QCoreApplication; runs a nested QEventLoop in the calling
// thread, which should be a worker thread (QtMultimediaPcmSource does the
// same). No GUI. The check through FfmpegAudioReader runs no event loop:
// it reads and compares in the calling thread until it is done, asking
// the cancellation token and the stall timeout as it reads.
//
// The recorder's own word is not taken for anything: it did not stop by
// itself at the end of the audio, it holds back the last encoder block
// until it is stopped, and it refuses most buffers while its queue is
// full. So every wait on it is bounded by `stallTimeoutMs` without any
// sign of progress, the recorder is stopped once it has reported all but
// that last block (or has been quiet for a while), and the end of the job
// is the decoded check, which also proves the stop lost nothing.
//
// encode() leaves the checked file under its temporary name.
// placeVerified() then flushes it without creating it (a temporary file
// that went away is a failure, never an empty FLAC), looks at it again
// (its size and its STREAMINFO block, with the MD5 of the samples, must be
// those that were checked), and renames it to the target by a rename that
// never replaces (renameNoReplace()). The target's size is read once more
// after the rename.
//
// 24 bit recordings are handed over in Qt's 32 bit sample format (Qt has
// no 24 bit one), and FFmpeg's FLAC encoder writes them as 24 bit. Measured
// bit for bit with Qt 6.11.1 and FFmpeg 6.1: the check compares every bit
// of every sample, and the STREAMINFO block must say 24 bit, so a Qt or
// FFmpeg that rounds them to 16 bit fails the encode, never writes a
// lossy file.
class QtFlacRecordingEncoder : public application::RecordingEncoder
{
public:
    explicit QtFlacRecordingEncoder(int stallTimeoutMs = 15000);

    // Whether this build can both encode FLAC (Qt Multimedia's backend)
    // and decode it for the check: through the decoder on FFmpeg's
    // libraries where it is in use, without asking QAudioDecoder at all;
    // otherwise asked of Qt the way QtMultimediaPcmSource::
    // decodingAvailable() does.
    static bool encodingAvailable();

    application::RecordingEncodeResult encode(const std::string &wavPath, const std::string &flacPath,
                                              const application::RecordingEncodeOptions &options) override;
    application::RecordingPlaceResult placeVerified(const application::VerifiedFlac &file,
                                                    const std::string &flacPath) override;

    // For tests: called with the path of the temporary file at three
    // points, to change the world there and see the encoder refuse: the
    // first in encode(), the last two in placeVerified(). And one inside
    // the check's reads.
    struct TestHooks
    {
        // Before the check: to damage the file.
        std::function<void(const std::string &)> beforeCheck;
        // Before the file is flushed and looked at again for placing.
        std::function<void(const std::string &)> beforePlace;
        // After the last look at the target, right before the rename.
        std::function<void(const std::string &)> beforeRename;
        // Through FfmpegAudioReader only: called each time the reader asks
        // whether to stop while it reads the encoded file for the check,
        // to make a read slow or to cancel in the middle of one.
        std::function<void()> duringCheckRead;
    };
    void setBeforeCheckForTests(std::function<void(const std::string &)> hook) { m_hooks.beforeCheck = std::move(hook); }
    void setBeforePlaceForTests(std::function<void(const std::string &)> hook) { m_hooks.beforePlace = std::move(hook); }
    void setBeforeRenameForTests(std::function<void(const std::string &)> hook)
    {
        m_hooks.beforeRename = std::move(hook);
    }
    void setDuringCheckReadForTests(std::function<void()> hook) { m_hooks.duringCheckRead = std::move(hook); }

private:
    int m_stallTimeoutMs;
    TestHooks m_hooks;
};

}  // namespace seabass::infrastructure::audio
