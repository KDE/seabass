// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// QtFlacRecordingEncoder, keeping a recording as FLAC, against WAVs this
// test writes from a known signal (tones under noise that reaches every
// bit):
//
//   - 16 bit mono and stereo at 44.1, 48, 88.2 and 96 kHz, and 24 bit,
//     come out as a FLAC that decodes, through a decoder of the test's
//     own, to the signal, sample for sample, every channel, no frame more
//     or less; WAVE_FORMAT_EXTENSIBLE and RF64 headers likewise;
//   - progress runs from 0 to just short of 1 (the placing is the rest)
//     and never back, and the encoder works from a worker thread;
//   - a WAV cut short, not a WAV, another sample format, an unfinished
//     header: refused, nothing written;
//   - a target that exists: refused, left as it was; a folder that is a
//     file, a folder in the way of the temporary file: refused;
//   - a FLAC damaged after the encoding (cut, or bytes changed): the check
//     refuses it, nothing under the target's name;
//   - a cancel while encoding and while checking: no temporary file, no
//     target;
//   - the FLAC's own MD5 (STREAMINFO) is the MD5 the test computes from the
//     signal it generated, a check that goes through no decoder;
//   - a valid FLAC of other audio with its MD5 zeroed, and a 24 bit FLAC
//     that differs from the WAV in the lowest byte of one sample only, put
//     in the place of the encoded file: the comparison itself refuses them;
//   - a WAV with bytes after its data chunk: chunks, zero bytes to the end
//     (up to a second of audio), an ID3v1 block at the end, and after an
//     odd data chunk a chunk without the pad byte that ends exactly at the
//     end are fine; anything else (a stale size with frames after it, a raw
//     ID3v2 tag, a stray pad byte before a LIST, more than a second of
//     zeros) is refused with the two lengths, counted in whole frames, the
//     choice to keep an unfinished one or not;
//   - a recording whose header was not completed (a data size of 0 or
//     0xFFFFFFFF in a plain RIFF, one past the end), 16 and 24 bit, with a
//     partial last frame: refused, saying so with both lengths where there
//     are two, without the choice; with it, every whole frame is kept, the
//     partial frame reported, STREAMINFO's total the frames kept and the
//     FLAC the signal of those frames;
//   - RF64 with a data size of 0 is refused with a plain reason, and a file
//     without one whole frame, or cut before its data chunk, holds no
//     audio; a declared length over 100 hours, or an RF64 one over a
//     thousand times what the file holds, is not usable and not said as a
//     length; one that prints as the length held is said with the bytes
//     missing;
//   - a plain RIFF over 4 GB (sparse) whose data size is 0 or 0xFFFFFFFF
//     is unfinished (no size) and read to its end with the choice; over
//     4 GB with any other data size it is refused;
//   - pinned as they are: a header without a size followed by a long run
//     of zeros, by a LIST chunk or by an ID3v1 block reads all of it as
//     audio to the end, and more than a second of digital silence inside
//     the declared data of a finished file is audio like any other;
//   - the temporary file is named "<FLAC>.<16 hex>.seabass-encode-tmp",
//     and the recorder writes under that name (no extension added);
//   - a temporary name too long for the filesystem: refused, saying so;
//   - a rename through a hard link whose old name could not be removed:
//     the second name is removed again, and when that is not possible, its
//     path is said and reported as a leftover;
//   - a temporary file that cannot be taken away after a failure (a folder
//     under its name): reported as left behind, with its path;
//   - encode() leaves the proven file unplaced and placeVerified() gives
//     it the target's name (every encode here goes through both);
//   - the temporary file taken away or changed after the check: refused,
//     no empty or other file under the target's name; a file that appears
//     at the target right before the rename: not replaced;
//   - another job's temporary file beside the target is left alone; the
//     FLAC is not executable.
//
// Where the build has the decoder on FFmpeg's libraries
// (SEABASS_HAVE_FFMPEG_DECODER), the cases that go through the check run
// twice, once with the check through FfmpegAudioReader and once through
// QAudioDecoder (setOwnDecoderInUseForTesting), each in a folder of its
// own; the silent starts are QAudioDecoder's and run through it only. And
// through FfmpegAudioReader alone:
//   - its integers, read from FLACs this test writes byte by byte (16, 24
//     and 32 bit, full scale both ways, odd lowest bits), are the samples
//     written, integer for integer, and next() still gives them as the
//     same floats as before for 16 and 24 bit; a FLAC the encoder wrote
//     reads back as the signal. 32 bit FLAC is held to exact integers from
//     libavcodec 60 on (FFmpeg 6), the library loaded at run time; below
//     it to exact integers, an error or a damaged packet, never wrong
//     samples without one. The output says which;
//   - a decoder other than FLAC's or signed PCM's (a mu-law WAV) is
//     refused by nextIntegers();
//   - a 32 bit FLAC in the place of a 24 bit recording's is refused by
//     the STREAMINFO check, before any decoding; one whose STREAMINFO says
//     the recording's 24 bit and whose frames say 16 bit gets past that
//     and is refused by the decoding;
//   - a packet damaged after the encoding is refused as damaged; a FLAC
//     cut at a frame boundary as fewer frames, one with its audio twice
//     as more audio (both paths);
//   - a read made slow past the stall timeout ends the check as a stall,
//     and a cancel during a read is a cancel, with nothing compared after
//     it.
// The output says which of the two ran; a build without the libraries
// says that it has only the one.
//
//   recording_encoder_test SCRATCH_DIR [--long [MINUTES]]
//
// With --long it encodes one WAV of several minutes (10, or MINUTES) and
// checks that the process's peak memory grew by much less than the WAV
// (the WAV is read and checked a piece at a time), and prints the time
// the encoding took.
//
// No encoding backend is a FAIL, not a skip (docs/testing.md).

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#define PSAPI_VERSION 2
// Before <windows.h>: its min and max macros break std::min and std::max
// in the headers below.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

#ifdef SEABASS_HAVE_FFMPEG_DECODER
#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/ffmpeg_audio_reader.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/version.h>
}
#endif
#include "infrastructure/audio/flac_stream_info.hpp"
#include "infrastructure/audio/qt_decoder_start.hpp"
#include "infrastructure/audio/qt_flac_recording_encoder.hpp"
#include "infrastructure/audio/recording_file_steps.hpp"
#include "infrastructure/audio/wav_pcm_file.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "recording_test_support.hpp"

#if !defined(_WIN32)
#include <cerrno>
#include <unistd.h>
#endif

using namespace seabass;
using infrastructure::audio::QtFlacRecordingEncoder;
using infrastructure::audio::RecordingEncodeTempSuffix;
using recording_test::WavSpec;
namespace fs = std::filesystem;

namespace
{
int failures = 0;
// Which check the cases run through, for the failures they print.
std::string checkPath;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << checkPath << what << "\n";
        ++failures;
    }
}

bool exists(const std::string &path)
{
    std::error_code ec;
    return fs::exists(pathFromUtf8(path), ec);
}

std::string readAll(const std::string &path)
{
    std::ifstream in(pathFromUtf8(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The encoder's temporary files beside `flac`: names that start with the
// FLAC's name and end in the suffix.
std::vector<std::string> tempsBeside(const std::string &flac)
{
    const fs::path path = pathFromUtf8(flac);
    const std::string prefix = pathToUtf8(path.filename()) + ".";
    const std::string suffix = RecordingEncodeTempSuffix;
    std::vector<std::string> found;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(path.parent_path(), ec)) {
        const std::string name = pathToUtf8(entry.path().filename());
        if (name.size() > prefix.size() + suffix.size() && name.compare(0, prefix.size(), prefix) == 0
            && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            found.push_back(name);
        }
    }
    return found;
}

// Nothing of the encoder's is left beside `flac`.
bool noTempBeside(const std::string &flac)
{
    return tempsBeside(flac).empty();
}

// The FLAC's STREAMINFO MD5 set to zero, as an encoder that did not
// compute it leaves it. STREAMINFO is the first block, right after
// "fLaC" and its four byte block header; the MD5 is its last 16 bytes.
bool zeroMd5(const std::string &flac)
{
    const auto info = infrastructure::audio::readFlacStreamInfo(pathFromUtf8(flac));
    std::fstream file(pathFromUtf8(flac), std::ios::in | std::ios::out | std::ios::binary);
    char head[42] = {};
    file.read(head, 42);
    if (!info || !file || std::string(head, 4) != "fLaC"
        || !std::equal(info->md5.begin(), info->md5.end(), reinterpret_cast<unsigned char *>(head) + 26)) {
        return false;
    }
    file.seekp(26);
    file.write(std::string(16, '\0').data(), 16);
    return static_cast<bool>(file);
}

void copyOver(const std::string &from, const std::string &to)
{
    fs::copy_file(pathFromUtf8(from), pathFromUtf8(to), fs::copy_options::overwrite_existing);
}

struct Run
{
    // encode()'s answer, and when it encoded, placeVerified()'s: a placing
    // that failed makes it not encoded, with the placing's error.
    application::RecordingEncodeResult result;
    application::RecordingPlaceResult placed;
    // The proven file encode() left under its temporary name.
    std::string unplacedPath;
    std::vector<double> progress;
};

// Encodes `wav` and places the proven file at `flac`, as the keep job
// does: a placing that fails leaves the file under its temporary name, and
// the caller removes it, as the keep job does.
Run encodeAndPlace(QtFlacRecordingEncoder &encoder, const std::string &wav, const std::string &flac,
                   const application::RecordingEncodeOptions &options)
{
    Run run;
    run.result = encoder.encode(wav, flac, options);
    if (!run.result.encoded) {
        return run;
    }
    run.unplacedPath = run.result.unplaced.path;
    run.placed = encoder.placeVerified(run.result.unplaced, flac);
    if (!run.placed.placed) {
        run.result.encoded = false;
        run.result.error = run.placed.error;
        if (!run.placed.leftUnderTargetName) {
            std::error_code ec;
            fs::remove(pathFromUtf8(run.unplacedPath), ec);
        }
    }
    return run;
}

Run encode(QtFlacRecordingEncoder &encoder, const std::string &wav, const std::string &flac,
           application::CancellationToken cancel = application::CancellationToken::none(),
           double cancelAt = 2.0, bool keepUnfinished = false)
{
    std::vector<double> progress;
    application::RecordingEncodeOptions options;
    options.cancel = cancel;
    options.keepUnfinished = keepUnfinished;
    options.progress = [&progress, cancel, cancelAt](double fraction) mutable {
        progress.push_back(fraction);
        if (fraction >= cancelAt) {
            cancel.cancel();
        }
    };
    Run run = encodeAndPlace(encoder, wav, flac, options);
    run.progress = std::move(progress);
    return run;
}

std::string name(const WavSpec &spec)
{
    return std::to_string(spec.bits) + "bit-" + std::to_string(spec.channels) + "ch-" + std::to_string(spec.rate) + "-"
        + std::to_string(spec.frames)
        + (spec.extensible ? "-ext" : "") + (spec.rf64 ? "-rf64" : "") + (spec.extraChunk ? "-list" : "");
}

// A WAV of `spec` encoded, then decoded by the test's own decoder and
// compared with the signal.
void roundTrip(const std::string &dir, const WavSpec &spec)
{
    const std::string label = name(spec);
    const std::string wav = dir + "/" + label + ".wav";
    const std::string flac = dir + "/" + label + ".flac";
    if (!recording_test::writeWav(wav, spec)) {
        check(false, label + ": the test could not write its WAV");
        return;
    }
    QtFlacRecordingEncoder encoder;
    const Run run = encode(encoder, wav, flac);
    check(run.result.encoded, label + ": encoded (" + run.result.error + ")");
    check(!run.result.cancelled && run.result.error.empty(), label + ": no error and no cancel beside encoded");
    check(run.result.framesInWav == spec.frames, label + ": the frames of the WAV are counted");
    check(run.result.framesVerified == spec.frames,
          label + ": every frame was checked (" + std::to_string(run.result.framesVerified) + ")");
    check(run.result.sampleRate == spec.rate && run.result.channels == spec.channels
              && run.result.bitsPerSample == spec.bits,
          label + ": the WAV's format is reported");
    check(noTempBeside(flac), label + ": no temporary file is left");
    const std::string mismatch = recording_test::compareWithSignal(recording_test::decodeAll(flac), spec);
    check(mismatch.empty(), label + ": the FLAC decodes to the signal: " + mismatch);
    // Without any decoder: the FLAC's own MD5 against the signal's.
    const auto info = infrastructure::audio::readFlacStreamInfo(pathFromUtf8(flac));
    check(info && info->md5 == recording_test::signalMd5(spec),
          label + ": the FLAC's STREAMINFO MD5 is the MD5 of the generated samples");
#if !defined(_WIN32)
    const fs::perms perms = fs::status(pathFromUtf8(flac)).permissions();
    check((perms & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) == fs::perms::none,
          label + ": the FLAC is not executable");
#endif

    bool monotonic = true;
    for (std::size_t i = 1; i < run.progress.size(); ++i) {
        monotonic = monotonic && run.progress[i] >= run.progress[i - 1];
    }
    // Short of 1: the placing, the caller's, is the rest.
    check(!run.progress.empty() && monotonic && run.progress.front() >= 0.0 && run.progress.back() > 0.99
              && run.progress.back() < 1.0,
          label + ": progress runs from 0 to just short of 1 and never back");
    check(run.result.unplaced.size > 0 && !exists(run.unplacedPath),
          label + ": encode() left the proven file unplaced, and placeVerified() gave it the FLAC's name");
    bool checkReported = false;
    for (const double p : run.progress) {
        checkReported = checkReported || (p > 0.6 && p < 1.0);
    }
    // A file shorter than a decoder buffer is checked in one step.
    check(checkReported || spec.frames < static_cast<std::uint64_t>(spec.rate),
          label + ": the check is part of the progress");
}

void formats(const std::string &dir)
{
    for (const int rate : {44100, 48000}) {
        for (const int channels : {1, 2}) {
            roundTrip(dir, WavSpec{rate, channels, 16, static_cast<std::uint64_t>(rate) * 3});
        }
    }
    // Lengths that are not whole seconds, and one shorter than an encoder
    // block: the recorder's duration is in whole milliseconds.
    roundTrip(dir, WavSpec{44100, 2, 16, 44100 * 2 + 1237});
    roundTrip(dir, WavSpec{48000, 1, 16, 1000});
    roundTrip(dir, WavSpec{44100, 2, 16, 4608 * 3 + 1});
    roundTrip(dir, WavSpec{96000, 2, 16, 96000 / 3 + 7});
    roundTrip(dir, WavSpec{88200, 2, 16, 88200 * 2});
    roundTrip(dir, WavSpec{96000, 1, 16, 96000 * 2});
    // Headers: extensible, RF64, and a chunk before the format.
    roundTrip(dir, WavSpec{48000, 2, 16, 48000 * 2, true});
    roundTrip(dir, WavSpec{44100, 2, 16, 44100 * 2, false, true});
    WavSpec withList{44100, 1, 16, 44100};
    withList.extraChunk = true;
    roundTrip(dir, withList);
    // Chunks after the audio, as recorders write them: a LIST, and an odd
    // sized one at the end without its pad byte.
    WavSpec listAfter{44100, 2, 16, 44100};
    listAfter.trailing = std::string("LIST\x0a\x00\x00\x00INFOabcdef", 18);
    roundTrip(dir, listAfter);
    WavSpec oddAfter{48000, 2, 16, 48000};
    oddAfter.trailing = std::string("cue \x04\x00\x00\x00" "abcdjunk\x03\x00\x00\x00xyz", 23);
    roundTrip(dir, oddAfter);
    // Zero bytes to the end (padding), after the audio and after a chunk.
    WavSpec padded{44100, 2, 16, 44100 + 3};
    padded.trailing = std::string(4093, '\0');
    roundTrip(dir, padded);
    WavSpec chunkThenPadding{44100, 1, 16, 44100 + 5};
    chunkThenPadding.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12) + std::string(777, '\0');
    roundTrip(dir, chunkThenPadding);
    // An ID3v1 block at the very end.
    WavSpec id3{44100, 2, 16, 44100 + 9};
    id3.trailing = "TAG" + std::string("Late Set") + std::string(117, ' ');
    roundTrip(dir, id3);
    // An odd data chunk (24 bit mono, an odd number of frames) and a chunk
    // right after it without the pad byte, ending at the end of the file.
    WavSpec oddData{44100, 1, 24, 44101};
    oddData.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12);
    roundTrip(dir, oddData);
}

// 24 bit through Qt's 32 bit sample format: the low byte must survive.
void twentyFourBit(const std::string &dir)
{
    roundTrip(dir, WavSpec{48000, 2, 24, 48000 * 3});
    roundTrip(dir, WavSpec{96000, 1, 24, 96000 * 2, true});
    roundTrip(dir, WavSpec{44100, 2, 24, 44100 * 2});
}

void refusals(const std::string &dir)
{
    QtFlacRecordingEncoder encoder;
    const auto refused = [&](const std::string &label, const std::string &wav, const std::string &flac,
                             const std::string &reason) {
        QElapsedTimer timer;
        timer.start();
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && !run.result.cancelled, label + ": refused");
        check(run.result.error.find(reason) != std::string::npos,
              label + ": the reason says \"" + reason + "\": " + run.result.error);
        check(noTempBeside(flac), label + ": no temporary file");
        check(timer.elapsed() < 5000, label + ": refused at once, not after a stall");
        return run;
    };

    // Cut short: the data chunk says more than the file holds.
    {
        const std::string wav = dir + "/cut.wav";
        const std::string flac = dir + "/cut.flac";
        WavSpec spec{44100, 2, 16, 44100};
        spec.declaredDataBytes = 44100 * 4 * 2;
        recording_test::writeWav(wav, spec);
        refused("cut short", wav, flac, "it declares 0:02 of audio, and the file holds 0:01");
        check(!exists(flac), "cut short: no FLAC");
    }
    // Not a WAV.
    {
        const std::string wav = dir + "/text.wav";
        std::ofstream(pathFromUtf8(wav)) << "this is a text file, not audio at all, but long enough to be read\n";
        refused("not a WAV", wav, dir + "/text.flac", "not a WAV");
        check(!exists(dir + "/text.flac"), "not a WAV: no FLAC");
    }
    // A header that never got its length.
    {
        const std::string wav = dir + "/unfinished.wav";
        WavSpec spec{44100, 2, 16, 44100};
        spec.declaredDataBytes = 0xFFFFFFFFU;
        recording_test::writeWav(wav, spec);
        refused("unfinished", wav, dir + "/unfinished.flac", "its header was not completed: it does not say how long");
    }
    // A sample format that is not read: 8 bit, written by hand.
    {
        const std::string wav = dir + "/eight.wav";
        std::ofstream out(pathFromUtf8(wav), std::ios::binary);
        out.write("RIFF\x2c\x01\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x44\xac\x00\x00"
                  "\x01\x00\x08\x00" "data" "\x08\x01\x00\x00",
                  44);
        out.write(std::string(264, '\x80').data(), 264);
        out.close();
        refused("8 bit", wav, dir + "/eight.flac", "only 16 and 24 bit");
    }
    // A plain RIFF over 4 GB: its 32 bit sizes cannot say how long it is.
    // Grown with resize_file, which leaves a sparse file where the
    // filesystem can.
    {
        const std::string wav = dir + "/huge.wav";
        recording_test::writeWav(wav, WavSpec{44100, 2, 16, 44100});
        fs::resize_file(pathFromUtf8(wav), (std::uintmax_t{1} << 32) + 4096);
        refused("over 4 GB", wav, dir + "/huge.flac", "over 4 GB");
        fs::remove(pathFromUtf8(wav));
    }
    // A WAV that is not there.
    refused("missing", dir + "/nothing-here.wav", dir + "/nothing-here.flac", "could not be");

    const std::string good = dir + "/good.wav";
    recording_test::writeWav(good, WavSpec{44100, 2, 16, 44100});
    // A target that exists is not replaced.
    {
        const std::string flac = dir + "/existing.flac";
        std::ofstream(pathFromUtf8(flac)) << "keep me";
        refused("existing target", good, flac, "exists already");
        check(readAll(flac) == "keep me", "existing target: left as it was");
    }
    // A target folder that cannot be written: a file is where the folder
    // would be.
    {
        const std::string folder = dir + "/a-file-not-a-folder";
        std::ofstream(pathFromUtf8(folder)) << "x";
        refused("folder is a file", good, folder + "/out.flac", "not a folder");
    }
    // Another job's temporary file (or a leftover of one that was
    // killed) beside the target: left alone, and the encoding works.
    {
        const std::string flac = dir + "/beside.flac";
        const std::string other = flac + ".0123456789abcdef" + RecordingEncodeTempSuffix;
        std::ofstream(pathFromUtf8(other)) << "another job's file";
        const Run run = encode(encoder, good, flac);
        check(run.result.encoded, "another temporary file beside: encoded (" + run.result.error + ")");
        check(readAll(other) == "another job's file", "another temporary file beside: left as it was");
        check(tempsBeside(flac) == std::vector<std::string>{pathToUtf8(pathFromUtf8(other).filename())},
              "another temporary file beside: only that one is there afterwards");
    }
    // The FLAC under the recording's own name: refused, the recording
    // untouched.
    {
        const std::string wav = dir + "/own-name.wav";
        recording_test::writeWav(wav, WavSpec{44100, 2, 16, 44100});
        const std::string before = readAll(wav);
        refused("the recording's own name", wav, wav, "the recording itself");
        check(readAll(wav) == before, "the recording's own name: the recording is as it was");
    }
}

// A header that declares less than the file holds, and garbage after the
// audio: the header does not match the file, which is refused with the
// two lengths and nothing said of a cause. Never offered as unfinished.
void trailingBytes(const std::string &dir)
{
    QtFlacRecordingEncoder encoder;
    const auto refusedWith = [&](const std::string &label, const WavSpec &spec, const std::string &reason) {
        const std::string wav = dir + "/" + label + ".wav";
        const std::string flac = dir + "/" + label + ".flac";
        recording_test::writeWav(wav, spec);
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && !run.result.cancelled && !run.result.unfinished, label + ": refused, not as unfinished");
        check(run.result.error.find(reason) != std::string::npos,
              label + ": the reason says \"" + reason + "\": " + run.result.error);
        check(run.result.error.find("the header does not match the file") != std::string::npos
                  && run.result.error.find("pulled") == std::string::npos
                  && run.result.error.find("power") == std::string::npos,
              label + ": only what is known is said: " + run.result.error);
        check(!exists(flac) && noTempBeside(flac), label + ": nothing written");
        // Not with the choice either: it is not offered.
        const Run chosen = encode(encoder, wav, flac, application::CancellationToken::none(), 2.0, true);
        check(!chosen.result.encoded && !exists(flac) && noTempBeside(flac), label + ": with the choice, refused too");
    };
    // Two minutes of frames, the header says one (a stale size).
    WavSpec stale{44100, 2, 16, 44100 * 120};
    stale.declaredDataBytes = 44100 * 4 * 60;
    refusedWith("stale-size", stale, "its header declares 1:00 of audio and the file could hold 2:00");
    // A finished file and a raw ID3v2 tag after it.
    WavSpec id3v2{44100, 2, 16, 44100 * 3};
    id3v2.trailing = std::string("ID3\x04\x00\x00\x00\x00\x02\x01", 10) + "TIT2" + std::string(253, '\x05');
    refusedWith("raw-id3v2", id3v2, "its header declares 0:03 of audio and the file could hold 0:03 (267 bytes more");
    // A stray pad byte before a LIST chunk (the data chunk is even).
    WavSpec strayPad{44100, 2, 16, 44100 * 3};
    strayPad.trailing = std::string(1, '\0') + std::string("LIST\x04\x00\x00\x00INFO", 12);
    refusedWith("stray-pad-before-list", strayPad,
                "its header declares 0:03 of audio and the file could hold 0:03 (13 bytes more");
    // More than a second of zero bytes after the audio: digital silence
    // that long is not taken for padding.
    WavSpec longZeros{44100, 2, 16, 44100 * 2};
    longZeros.trailing = std::string(44100 * 4 + 4, '\0');
    refusedWith("zeros-over-a-second", longZeros, "its header declares 0:02 of audio and the file could hold 0:03");
    WavSpec chunkThenLongZeros{44100, 2, 16, 44100 * 2};
    chunkThenLongZeros.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12) + std::string(44100 * 4 + 1, '\0');
    refusedWith("chunk-then-zeros-over-a-second", chunkThenLongZeros, "the header does not match the file");
    // Not zero, not a chunk, not whole frames: refused, the room counted
    // in whole frames only.
    WavSpec garbage{44100, 2, 16, 44100};
    garbage.trailing = std::string(4095, '\x7f');
    refusedWith("garbage-after", garbage, "the header does not match the file");
    WavSpec roomInFrames{44100, 2, 16, 44100 * 2};
    roomInFrames.declaredDataBytes = 44100 * 4;
    roomInFrames.trailing = std::string(44100 * 4 * 59 + 3, '\x01');  // 59 s and 3 bytes of garbage
    refusedWith("room-in-frames", roomInFrames, "its header declares 0:01 of audio and the file could hold 1:01");
    // Zero bytes that stop short of the end are not padding.
    WavSpec zerosThenJunk{44100, 2, 16, 44100};
    zerosThenJunk.trailing = std::string(100, '\0') + "junk!";
    refusedWith("zeros-then-junk", zerosThenJunk, "the header does not match the file");
    // An ID3v1 block that is not at the very end.
    WavSpec id3NotAtEnd{44100, 2, 16, 44100};
    id3NotAtEnd.trailing = "TAG" + std::string(125, ' ') + "x";
    refusedWith("id3-not-at-end", id3NotAtEnd, "the header does not match the file");
    // After an odd data chunk, a chunk without the pad byte that does not
    // end at the end of the file.
    WavSpec oddDataRunsOn{44100, 1, 24, 44101};
    oddDataRunsOn.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12) + "zz";
    refusedWith("odd-data-runs-on", oddDataRunsOn, "the header does not match the file");
    // ... nor with zero bytes after it: the walk without the pad byte
    // takes chunks only, to the very end.
    WavSpec oddDataThenZeros{44100, 1, 24, 44101};
    oddDataThenZeros.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12) + std::string(4, '\0');
    refusedWith("odd-data-then-zeros", oddDataThenZeros, "the header does not match the file");
    WavSpec runsPast{44100, 2, 16, 44100};
    runsPast.trailing = std::string("LIST\xff\x00\x00\x00INFO", 12);
    refusedWith("chunk-runs-past", runsPast, "the header does not match the file");
    WavSpec secondData{44100, 2, 16, 44100};
    secondData.trailing = std::string("data\x04\x00\x00\x00" "abcd", 12) + "x";
    refusedWith("second-data", secondData, "the header does not match the file");
}

// A recording the player did not finish, in each header state it leaves.
void unfinishedHeaders(const std::string &dir)
{
    struct Case
    {
        std::string label;
        WavSpec spec;
        std::uint64_t partialBytes;
    };
    std::vector<Case> cases;
    for (const int bits : {16, 24}) {
        const std::uint64_t frames = 48000 * 2 + 77;
        const std::uint32_t align = static_cast<std::uint32_t>(bits / 8 * 2);
        const std::string b = std::to_string(bits);
        // No size: 0 and 0xFFFFFFFF, a partial last frame after the audio.
        WavSpec noSize{48000, 2, bits, frames};
        noSize.declaredDataBytes = 0xFFFFFFFFU;
        noSize.trailing = std::string(align - 1, '\x11');
        cases.push_back({"unfinished-ffffffff-" + b, noSize, align - 1});
        WavSpec zero{48000, 2, bits, frames};
        zero.declaredDataBytes = 0;
        cases.push_back({"unfinished-zero-" + b, zero, 0});
        // More than the file holds, a partial frame at the end.
        WavSpec past{48000, 2, bits, frames};
        past.declaredDataBytes = static_cast<std::uint32_t>((frames + 48000) * align);
        past.trailing = std::string(1, '\x22');
        cases.push_back({"unfinished-past-end-" + b, past, 1});
        // Cut short ending in a partial frame of all but one byte.
        WavSpec pastPartial{48000, 2, bits, frames};
        pastPartial.declaredDataBytes = static_cast<std::uint32_t>((frames + 48000 * 60) * align);
        pastPartial.trailing = std::string(align - 1, '\x33');
        cases.push_back({"unfinished-past-end-partial-" + b, pastPartial, align - 1});
    }
    for (const Case &c : cases) {
        const std::string wav = dir + "/" + c.label + ".wav";
        if (!recording_test::writeWav(wav, c.spec)) {
            check(false, c.label + ": the test could not write its WAV");
            continue;
        }
        const std::string before = readAll(wav);
        QtFlacRecordingEncoder encoder;
        {
            const std::string flac = dir + "/" + c.label + "-refused.flac";
            const Run run = encode(encoder, wav, flac);
            check(!run.result.encoded && run.result.unfinished
                      && run.result.error.find("its header was not completed") != std::string::npos,
                  c.label + ": without the choice, refused as unfinished (" + run.result.error + ")");
            check(run.result.framesInWav == c.spec.frames, c.label + ": the frames the file holds are reported");
            check(run.result.sampleRate == c.spec.rate, c.label + ": and the rate, so a length can be said");
            const std::uint32_t align = static_cast<std::uint32_t>(c.spec.bits / 8 * c.spec.channels);
            const std::uint32_t declared = *c.spec.declaredDataBytes;
            if (declared == 0 || declared == 0xFFFFFFFFU) {
                check(!run.result.framesDeclared, c.label + ": no declared length");
            } else {
                check(run.result.framesDeclared == std::optional<std::uint64_t>(declared / align),
                      c.label + ": the declared length is reported");
                const std::string both = "it declares "
                    + domain::recordingClock(declared / align, c.spec.rate) + " of audio, and the file holds "
                    + domain::recordingClock(c.spec.frames, c.spec.rate);
                check(run.result.error.find(both) != std::string::npos,
                      c.label + ": both lengths said (\"" + both + "\"): " + run.result.error);
            }
            check(!exists(flac) && noTempBeside(flac), c.label + ": without the choice, nothing written");
        }
        const std::string flac = dir + "/" + c.label + ".flac";
        const Run run = encode(encoder, wav, flac, application::CancellationToken::none(), 2.0, true);
        check(run.result.encoded && run.result.unfinished, c.label + ": with the choice, encoded (" + run.result.error + ")");
        check(run.result.framesInWav == c.spec.frames && run.result.framesVerified == c.spec.frames,
              c.label + ": every whole frame kept and checked (" + std::to_string(run.result.framesVerified) + ")");
        check(run.result.partialFrameBytesDropped == c.partialBytes,
              c.label + ": the partial last frame is reported (" + std::to_string(run.result.partialFrameBytesDropped)
                  + " bytes)");
        const auto info = infrastructure::audio::readFlacStreamInfo(pathFromUtf8(flac));
        check(info && info->totalFrames == c.spec.frames, c.label + ": STREAMINFO's total is the frames kept");
        check(info && info->md5 == recording_test::signalMd5(c.spec), c.label + ": and its MD5 is of those frames");
        const std::string mismatch = recording_test::compareWithSignal(recording_test::decodeAll(flac), c.spec);
        check(mismatch.empty(), c.label + ": the FLAC decodes to the frames the file held: " + mismatch);
        check(readAll(wav) == before, c.label + ": the WAV is not written to");
    }
    // A finished WAV with the choice set: read as declared, not to the end.
    {
        WavSpec spec{44100, 2, 16, 44100};
        spec.trailing = std::string("LIST\x04\x00\x00\x00INFO", 12);
        const std::string wav = dir + "/finished-with-choice.wav";
        recording_test::writeWav(wav, spec);
        QtFlacRecordingEncoder encoder;
        const Run run = encode(encoder, wav, dir + "/finished-with-choice.flac", application::CancellationToken::none(),
                               2.0, true);
        check(run.result.encoded && !run.result.unfinished && run.result.framesInWav == spec.frames,
              "a finished WAV with the choice: read as its header declares");
    }
}

// What the reader makes of headers, without encoding: RF64 sizes, how much
// zero padding a finished file may have, and a file without one frame.
void headerReadings(const std::string &dir)
{
    using infrastructure::audio::WavPcmFile;
    using infrastructure::audio::WavReading;
    const auto read = [&](const std::string &label, const WavSpec &spec, WavReading reading) {
        const std::string wav = dir + "/" + label + ".wav";
        recording_test::writeWav(wav, spec);
        return std::make_unique<WavPcmFile>(pathFromUtf8(wav), reading);
    };
    // A finished WAV followed by a long run of zero bytes (sparse, 256 MB):
    // refused as more than padding, and opening it reads at most a second
    // of audio's worth of them, as the Recordings listing does for every
    // WAV on the stick. Up to a second of zeros is still read through.
    {
        const std::string wav = dir + "/zero-tail.wav";
        const WavSpec spec{48000, 2, 16, 48000};
        recording_test::writeWav(wav, spec);
        const std::uint64_t finished = fs::file_size(pathFromUtf8(wav));
        fs::resize_file(pathFromUtf8(wav), finished + (std::uint64_t{256} << 20));
        const std::uint64_t oneSecond = 48000 * 4;
        for (const WavReading reading : {WavReading::AsDeclared, WavReading::ToEndOfFile}) {
            const WavPcmFile file(pathFromUtf8(wav), reading);
            check(file.state() == WavPcmFile::State::Refused
                      && file.error().find("the header does not match the file") != std::string::npos,
                  "a long zero tail: refused as more than padding: " + file.error());
            check(file.bytesRead() <= 4096 + oneSecond,
                  "and opening it read " + std::to_string(file.bytesRead()) + " bytes, not the tail");
        }
        fs::resize_file(pathFromUtf8(wav), finished + oneSecond);
        const WavPcmFile padded(pathFromUtf8(wav));
        check(padded.isOpen() && padded.bytesRead() >= oneSecond && padded.bytesRead() <= 4096 + oneSecond,
              "a second of zeros: padding, read through (" + std::to_string(padded.bytesRead()) + " bytes)");
        fs::remove(pathFromUtf8(wav));
    }
    // RF64 with a data size of 0, in ds64 or in the data chunk too: not a
    // recorder that stopped, refused with a plain reason, either way.
    for (const auto chunkSize : {std::uint32_t{0xFFFFFFFFU}, std::uint32_t{0}}) {
        WavSpec spec{48000, 2, 24, 48000};
        spec.rf64 = true;
        spec.ds64DataBytes = 0;
        spec.declaredDataBytes = chunkSize;
        for (const WavReading reading : {WavReading::AsDeclared, WavReading::ToEndOfFile}) {
            const auto wav = read("rf64-zero", spec, reading);
            check(wav->state() == WavPcmFile::State::Refused && !wav->unfinished()
                      && wav->error().find("RF64 header does not say how long its audio is (the audio size in its "
                                           "ds64 chunk is 0)") != std::string::npos,
                  "RF64, ds64 data size 0, data chunk " + std::to_string(chunkSize) + ": refused, not unfinished: "
                      + wav->error());
        }
    }
    // RF64 whose data chunk says 0 and whose ds64 has the size: read as ds64 says.
    {
        WavSpec spec{48000, 2, 24, 48000};
        spec.rf64 = true;
        spec.declaredDataBytes = 0;
        const auto wav = read("rf64-chunk-zero", spec, WavReading::AsDeclared);
        check(wav->isOpen() && wav->layout().frames == spec.frames, "RF64, data chunk 0, ds64 right: read as ds64 says");
    }
    // Zero padding of exactly a second: a finished file.
    {
        WavSpec spec{44100, 2, 16, 44100};
        spec.trailing = std::string(44100 * 4, '\0');
        const auto wav = read("zeros-one-second", spec, WavReading::AsDeclared);
        check(wav->isOpen() && !wav->unfinished() && wav->layout().frames == spec.frames,
              "a second of zero padding: finished, read as declared (" + wav->error() + ")");
    }
    // ... one byte more: refused, both lengths.
    {
        WavSpec spec{44100, 2, 16, 44100};
        spec.trailing = std::string(44100 * 4 + 1, '\0');
        const auto wav = read("zeros-one-second-and-a-byte", spec, WavReading::ToEndOfFile);
        check(wav->state() == WavPcmFile::State::Refused && !wav->unfinished()
                  && wav->error() == "its header declares 0:01 of audio and the file could hold 0:02: the header does "
                                     "not match the file",
              "a second and a byte of zeros: refused with both lengths: " + wav->error());
    }
    // No whole frame held: refused, holds no audio, not offered as unfinished.
    for (const std::uint32_t declared : {std::uint32_t{0}, std::uint32_t{0xFFFFFFFFU}, std::uint32_t{4000}}) {
        WavSpec spec{44100, 2, 16, 0};
        spec.declaredDataBytes = declared;
        spec.trailing = std::string(3, '\x01');
        for (const WavReading reading : {WavReading::AsDeclared, WavReading::ToEndOfFile}) {
            const auto wav = read("no-frame", spec, reading);
            check(wav->state() == WavPcmFile::State::Refused && wav->holdsNoAudio() && !wav->unfinished()
                      && wav->error() == "it holds no audio",
                  "no whole frame, declared " + std::to_string(declared) + ": holds no audio: " + wav->error());
        }
    }
    {
        const auto wav = read("one-frame", WavSpec{44100, 2, 16, 1}, WavReading::AsDeclared);
        check(wav->isOpen() && !wav->holdsNoAudio(), "one frame: open, holds audio");
    }
    // Cut before its data chunk: holds no audio, the reason as before.
    {
        const std::string path = dir + "/no-data-chunk.wav";
        recording_test::writeWav(path, WavSpec{44100, 2, 16, 44100});
        fs::resize_file(pathFromUtf8(path), 36);
        for (const WavReading reading : {WavReading::AsDeclared, WavReading::ToEndOfFile}) {
            const WavPcmFile wav(pathFromUtf8(path), reading);
            check(wav.state() == WavPcmFile::State::Refused && wav.holdsNoAudio() && !wav.unfinished()
                      && wav.error() == "it holds no audio (no data chunk)",
                  "cut before its data chunk: holds no audio: " + wav.error());
        }
    }
    // Cut short by less than a second: both lengths print the same, and
    // the bytes missing are said.
    {
        WavSpec spec{48000, 2, 16, 48000 * 2 + 10};
        spec.declaredDataBytes = (48000 * 2 + 1010) * 4;
        const auto wav = read("cut-by-less-than-a-second", spec, WavReading::AsDeclared);
        check(wav->state() == WavPcmFile::State::Unfinished && wav->unfinished()
                  && wav->unfinished()->bytesMissing == 4000 && wav->unfinished()->declaredUsable
                  && wav->error() == "its header was not completed: it declares 0:02 of audio, and the file holds 0:02 "
                                     "(4000 bytes less than the header declares)",
              "cut short by less than a second: the bytes missing are said: " + wav->error());
    }
    // A declared length no recording has: over 100 hours in a plain RIFF
    // cannot be (4 GB at 44.1 kHz mono 16 bit is 13.5 hours), so RF64:
    // 101 hours declared for 400 seconds of audio (less than a thousand
    // times it), and a thousand and one times the file's audio.
    {
        WavSpec spec{48000, 1, 16, 48000 * 400};
        spec.rf64 = true;
        spec.ds64DataBytes = 48000ULL * 2 * 3600 * 101;
        const auto wav = read("rf64-101-hours", spec, WavReading::AsDeclared);
        check(wav->state() == WavPcmFile::State::Unfinished && wav->unfinished()
                  && !wav->unfinished()->declaredUsable
                  && wav->error() == "its header was not completed: the header's length is not usable, and the file "
                                     "holds 6:40",
              "a declared length over 100 hours: not usable, not said as a length: " + wav->error());
        WavSpec hundred{48000, 1, 16, 48000 * 400};
        hundred.rf64 = true;
        hundred.ds64DataBytes = 48000ULL * 2 * 3600 * 100;
        const auto atLimit = read("rf64-100-hours", hundred, WavReading::AsDeclared);
        check(atLimit->unfinished() && atLimit->unfinished()->declaredUsable
                  && atLimit->error().find("it declares 100:00:00 of audio") != std::string::npos,
              "a declared length of 100 hours: said: " + atLimit->error());
        WavSpec factor{48000, 1, 16, 48000};
        factor.rf64 = true;
        factor.ds64DataBytes = 48000ULL * 2 * 1001;
        const auto beyond = read("rf64-factor", factor, WavReading::AsDeclared);
        check(beyond->unfinished() && !beyond->unfinished()->declaredUsable,
              "an RF64 size of more than a thousand times the audio held: not usable: " + beyond->error());
        WavSpec within{48000, 1, 16, 48000};
        within.rf64 = true;
        within.ds64DataBytes = 48000ULL * 2 * 1000;
        const auto within1000 = read("rf64-within-factor", within, WavReading::AsDeclared);
        check(within1000->unfinished() && within1000->unfinished()->declaredUsable
                  && within1000->error().find("it declares 16:40 of audio") != std::string::npos,
              "an RF64 size of a thousand times the audio held: said: " + within1000->error());
        WavSpec plainLong{44100, 1, 16, 44100};
        plainLong.declaredDataBytes = 0xFFFFFFF0U;  // 13.5 hours, cut to a second
        const auto plain = read("plain-cut-to-a-second", plainLong, WavReading::AsDeclared);
        check(plain->unfinished() && plain->unfinished()->declaredUsable
                  && plain->error().find("it declares 13:31:35 of audio") != std::string::npos,
              "a plain RIFF cut to a small part: its length is said, plain sizes are never absurd: " + plain->error());
    }
}

// Whether `decoded` holds, after the first `skipFrames` frames, exactly
// the 16 bit little endian stereo samples in `bytes` (whole frames only).
std::string compareWithBytes(const recording_test::Decoded &decoded, std::uint64_t skipFrames, const std::string &bytes)
{
    if (!decoded.error.empty()) {
        return decoded.error;
    }
    const std::uint64_t samples = bytes.size() / 4 * 2;
    if (decoded.samples.size() != skipFrames * 2 + samples) {
        return "decoded to " + std::to_string(decoded.samples.size()) + " samples, not "
            + std::to_string(skipFrames * 2 + samples);
    }
    for (std::uint64_t i = 0; i < samples; ++i) {
        const auto lo = static_cast<std::uint8_t>(bytes[2 * i]);
        const auto hi = static_cast<std::uint8_t>(bytes[2 * i + 1]);
        const auto v = static_cast<std::int16_t>(static_cast<std::uint16_t>(lo | (hi << 8)));
        if (decoded.samples[skipFrames * 2 + i] != recording_test::scaled32(v, 16)) {
            return "sample " + std::to_string(i) + " after frame " + std::to_string(skipFrames) + " differs";
        }
    }
    return {};
}

// What the reader makes of a header without a size followed by bytes that
// are no audio, and of digital silence inside a finished file. Pinned as
// they are: no behaviour of their own.
void trailingBytesWithoutASize(const std::string &dir)
{
    struct Case
    {
        std::string label;
        std::string trailing;
    };
    const std::vector<Case> cases = {
        {"zeros", std::string(44100 * 4 * 3, '\0')},  // three seconds of zero bytes
        {"list", std::string("LIST\x0a\x00\x00\x00INFOabcdef", 18)},
        {"id3v1", "TAG" + std::string("Late Set") + std::string(117, ' ')},
    };
    for (const Case &c : cases) {
        WavSpec spec{44100, 2, 16, 44100};
        spec.declaredDataBytes = 0xFFFFFFFFU;
        spec.trailing = c.trailing;
        const std::string label = "no size, then " + c.label;
        const std::string wav = dir + "/nosize-" + c.label + ".wav";
        const std::string flac = dir + "/nosize-" + c.label + ".flac";
        recording_test::writeWav(wav, spec);
        QtFlacRecordingEncoder encoder;
        const Run run = encode(encoder, wav, flac, application::CancellationToken::none(), 2.0, true);
        const std::uint64_t extraFrames = c.trailing.size() / 4;
        check(run.result.encoded && run.result.unfinished && !run.result.framesDeclared,
              label + ": kept as a header without a size, read to the end (" + run.result.error + ")");
        check(run.result.framesInWav == spec.frames + extraFrames
                  && run.result.partialFrameBytesDropped == c.trailing.size() % 4,
              label + ": every byte after the header is audio, a partial frame left out ("
                  + std::to_string(run.result.framesInWav) + " frames)");
        const recording_test::Decoded decoded = recording_test::decodeAll(flac);
        recording_test::Decoded head = decoded;
        head.samples.resize(std::min<std::size_t>(head.samples.size(), spec.frames * 2));
        check(recording_test::compareWithSignal(head, spec).empty(), label + ": the recording's frames come first");
        check(compareWithBytes(decoded, spec.frames, c.trailing.substr(0, extraFrames * 4)).empty(),
              label + ": and the bytes after them follow as samples: "
                  + compareWithBytes(decoded, spec.frames, c.trailing.substr(0, extraFrames * 4)));
    }
    // A finished file with a second and a half of digital silence inside
    // its declared data: audio like any other, kept as it is.
    {
        WavSpec spec{44100, 2, 16, 44100 * 4};
        const std::string wav = dir + "/silence-inside.wav";
        const std::string flac = dir + "/silence-inside.flac";
        recording_test::writeWav(wav, spec);
        {
            std::fstream file(pathFromUtf8(wav), std::ios::in | std::ios::out | std::ios::binary);
            file.seekp(44 + 44100 * 4);  // from the second second on
            const std::string zeros(44100 * 4 * 3 / 2, '\0');
            file.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        }
        const std::string data = readAll(wav).substr(44);
        QtFlacRecordingEncoder encoder;
        const Run run = encode(encoder, wav, flac);
        check(run.result.encoded && !run.result.unfinished && run.result.framesInWav == spec.frames,
              "silence inside a finished file: kept as declared, not unfinished (" + run.result.error + ")");
        check(compareWithBytes(recording_test::decodeAll(flac), 0, data).empty(),
              "silence inside a finished file: the FLAC holds the file's samples, the silence included");
    }
}

// A plain RIFF over 4 GB: unfinished when it declares no size, refused
// with any other. Sparse files: the reader looks at the header only.
void overFourGigabytes(const std::string &dir)
{
    using infrastructure::audio::WavPcmFile;
    using infrastructure::audio::WavReading;
    using infrastructure::audio::WavUnfinished;
    const std::uint64_t size = (std::uint64_t{1} << 32) + 4096 + 2;
    for (const std::uint32_t declared : {std::uint32_t{0xFFFFFFFFU}, std::uint32_t{0}}) {
        const std::string wav = dir + "/huge-nosize.wav";
        WavSpec spec{48000, 2, 24, 48000};
        spec.declaredDataBytes = declared;
        recording_test::writeWav(wav, spec);
        fs::resize_file(pathFromUtf8(wav), size);
        const std::string label = "over 4 GB, data size " + std::to_string(declared);
        const std::uint64_t frames = (size - 44) / 6;
        {
            const WavPcmFile file(pathFromUtf8(wav), WavReading::AsDeclared);
            check(file.state() == WavPcmFile::State::Unfinished && file.unfinished()
                      && file.unfinished()->kind == WavUnfinished::Kind::NoSize
                      && file.unfinished()->framesHeld == frames && file.unfinished()->partialFrameBytes == (size - 44) % 6,
                  label + ": unfinished, no size, every whole frame held counted: " + file.error());
            check(file.error().find("does not say how long the audio is") != std::string::npos
                      && file.error().find("holds " + domain::recordingClock(frames, 48000) + " of audio")
                          != std::string::npos
                      && frames / 48000 > 4 * 3600,
                  label + ": the reason says the hours it holds: " + file.error());
        }
        {
            const WavPcmFile file(pathFromUtf8(wav), WavReading::ToEndOfFile);
            check(file.isOpen() && file.layout().frames == frames, label + ": with the choice, read to its end");
            std::vector<std::byte> last(6);
            bool read = file.isOpen();
            try {
                if (read) {
                    file.readFrames(frames - 1, last);
                }
            } catch (const std::exception &) {
                read = false;
            }
            check(read, label + ": its last whole frame, past 4 GB, can be read");
        }
        fs::remove(pathFromUtf8(wav));
    }
    {
        const std::string wav = dir + "/huge-sized.wav";
        WavSpec spec{48000, 2, 24, 48000};
        recording_test::writeWav(wav, spec);
        fs::resize_file(pathFromUtf8(wav), size);
        for (const WavReading reading : {WavReading::AsDeclared, WavReading::ToEndOfFile}) {
            const WavPcmFile file(pathFromUtf8(wav), reading);
            check(file.state() == WavPcmFile::State::Refused && !file.unfinished()
                      && file.error().find("over 4 GB") != std::string::npos,
                  "over 4 GB with a data size: refused, not unfinished: " + file.error());
        }
        fs::remove(pathFromUtf8(wav));
    }
}

// The temporary file's name, and what the filesystem cannot take.
void temporaryNames(const std::string &dir)
{
    const WavSpec spec{44100, 2, 16, 44100};
    const std::string wav = dir + "/names.wav";
    recording_test::writeWav(wav, spec);
    {
        QtFlacRecordingEncoder encoder;
        std::string seen;
        bool there = false;
        encoder.setBeforeCheckForTests([&](const std::string &temp) {
            seen = temp;
            there = exists(temp);
        });
        const std::string flac = dir + "/named.flac";
        const Run run = encode(encoder, wav, flac);
        const std::string name = pathToUtf8(pathFromUtf8(seen).filename());
        const std::string suffix = ".seabass-encode-tmp";  // as written, not the constant
        check(run.result.encoded, "temporary name: encoded (" + run.result.error + ")");
        check(name.size() == std::string("named.flac").size() + 1 + 16 + suffix.size()
                  && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0
                  && name.find(".flac.") == std::string("named").size(),
              "temporary name: <FLAC>.<16 hex>.seabass-encode-tmp, no audio extension last: " + name);
        check(there, "temporary name: the recorder wrote under exactly that name");
        // The keep job's name budget (KeepRecordingRequest::tempNameExtraBytes)
        // is what the encoder's name really adds.
        check(name.size() == std::string("named.flac").size() + infrastructure::audio::recordingTempNameExtraBytes(),
              "temporary name: it adds recordingTempNameExtraBytes() to the FLAC's name: " + name);
    }
    // The longest path the media libraries take on Windows, counted in
    // UTF-16 units as Windows counts it (a character past U+FFFF is two),
    // and the plain refusal past it. Asked of the rule on every platform;
    // the encoder applies it on Windows only.
    {
        using infrastructure::audio::MaxMediaPathUnits;
        using infrastructure::audio::mediaPathProblem;
        using infrastructure::audio::utf16Units;
        const std::string folder = "/m/" + std::string(200, 'f');
        const auto pathOf = [&folder](std::size_t units) {
            return pathFromUtf8(folder + "/" + std::string(units - folder.size() - 1, 'n'));
        };
        check(utf16Units(pathOf(MaxMediaPathUnits)) == MaxMediaPathUnits
                  && mediaPathProblem(pathOf(MaxMediaPathUnits)).empty(),
              "a path of 259 units is handed to the media libraries");
        const std::string tooLong = mediaPathProblem(pathOf(MaxMediaPathUnits + 1));
        check(tooLong.find("260 characters long") != std::string::npos
                  && tooLong.find("at most 259") != std::string::npos
                  && tooLong.find(folder) != std::string::npos,
              "one of 260 is refused, saying how long it is and how long it may be: " + tooLong);
        // U+1F3B5 (four bytes of UTF-8, two UTF-16 units) and U+00E9 (two
        // bytes, one unit).
        const fs::path wide = pathFromUtf8("/m/\xF0\x9F\x8E\xB5\xC3\xA9.flac");
        check(utf16Units(wide) == 3 + 2 + 1 + 5, "UTF-16 units are counted as Windows counts them: "
                                                  + std::to_string(utf16Units(wide)));
    }
    // A name the FLAC fits and its temporary name does not.
    {
        QtFlacRecordingEncoder encoder;
        const std::string flac = dir + "/" + std::string(230, 'n') + ".flac";
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && run.result.error.find("too long") != std::string::npos
                  && run.result.error.find("recording itself") == std::string::npos,
              "a temporary name too long: refused, saying so (" + run.result.error + ")");
        check(!exists(flac), "a temporary name too long: nothing written");
    }
#if !defined(_WIN32)
    using infrastructure::NoReplaceRenameCalls;
    using infrastructure::setNoReplaceRenameCallsForTests;
    const auto noAtomic = [](const char *, const char *) {
        errno = EINVAL;
        return -1;
    };
    // The old name could not be removed by the rename: removed again.
    {
        setNoReplaceRenameCallsForTests({noAtomic, {}, [](const char *) {
                                             errno = EBUSY;
                                             return -1;
                                         }});
        QtFlacRecordingEncoder encoder;
        const std::string flac = dir + "/second-name.flac";
        const Run run = encode(encoder, wav, flac);
        setNoReplaceRenameCallsForTests({});
        check(run.result.encoded && run.placed.notes.empty() && run.placed.leftBehind.empty(),
              "old name left by the rename: encoded, nothing to say, nothing left (" + run.result.error + ")");
        check(noTempBeside(flac), "old name left by the rename: removed again");
    }
    // ... and when that is not possible either, its path is said. Here the
    // old name is another file by then, which is never removed.
    {
        setNoReplaceRenameCallsForTests({noAtomic, {}, [](const char *path) {
                                             ::unlink(path);
                                             std::ofstream(path) << "another file now";
                                             errno = EBUSY;
                                             return -1;
                                         }});
        QtFlacRecordingEncoder encoder;
        const std::string flac = dir + "/second-name-stays.flac";
        const Run run = encode(encoder, wav, flac);
        setNoReplaceRenameCallsForTests({});
        const std::vector<std::string> left = tempsBeside(flac);
        check(run.result.encoded && left.size() == 1 && run.placed.notes.size() == 1
                  && run.placed.notes.front().find(left.empty() ? std::string("?") : left.front()) != std::string::npos,
              "a second name that stays: encoded, and its path said: "
                  + (run.placed.notes.empty() ? std::string() : run.placed.notes.front()));
        check(!left.empty() && run.placed.leftBehind == run.unplacedPath
                  && pathToUtf8(pathFromUtf8(run.placed.leftBehind).filename()) == left.front(),
              "a second name that stays: reported as a leftover, with its path: " + run.placed.leftBehind);
    }
#endif
}

// The comparison itself, with the MD5 out of the way: a FLAC that is valid
// in every other respect but holds other samples is refused.
void comparisonAlone(const std::string &dir)
{
    const auto refusedWith = [&](const std::string &label, const WavSpec &spec, const WavSpec &other,
                                 const std::function<void(const std::string &)> &changeOtherWav,
                                 const std::string &where = {}) {
        const std::string wav = dir + "/" + label + ".wav";
        const std::string otherWav = dir + "/" + label + "-other.wav";
        const std::string otherFlac = dir + "/" + label + "-other.flac";
        recording_test::writeWav(wav, spec);
        recording_test::writeWav(otherWav, other);
        if (changeOtherWav) {
            changeOtherWav(otherWav);
        }
        QtFlacRecordingEncoder plain;
        const Run made = encode(plain, otherWav, otherFlac);
        check(made.result.encoded, label + ": the other FLAC is made (" + made.result.error + ")");
        check(zeroMd5(otherFlac), label + ": the other FLAC's MD5 is zeroed");
        QtFlacRecordingEncoder encoder(5000);
        encoder.setBeforeCheckForTests([&](const std::string &temp) { copyOver(otherFlac, temp); });
        const std::string flac = dir + "/" + label + ".flac";
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && run.result.error.find("differs from the recording" + where) != std::string::npos,
              label + ": refused by the comparison (" + run.result.error + ")");
        check(!exists(flac) && noTempBeside(flac), label + ": nothing under the target's name, no temporary file");
    };
    // Other audio of the same format and length.
    WavSpec other{44100, 2, 16, 44100 * 2};
    other.variant = 7;
    refusedWith("other-audio", WavSpec{44100, 2, 16, 44100 * 2}, other, {});
    // 24 bit, one sample's lowest byte one higher, the rest the same.
    const WavSpec deep{48000, 2, 24, 48000 * 2};
    refusedWith("lowest-byte", deep, deep, [](const std::string &path) {
        std::fstream file(pathFromUtf8(path), std::ios::in | std::ios::out | std::ios::binary);
        // Frame 30000, channel 2: its lowest byte, after the 44 byte header.
        const std::streamoff at = 44 + 30000 * 6 + 3;
        char byte = 0;
        file.seekg(at);
        file.read(&byte, 1);
        byte = static_cast<char>(byte ^ 0x01);
        file.seekp(at);
        file.write(&byte, 1);
    }, " at frame 30000, channel 2");
}

// The file that gets the target's name is the file that was checked.
void placement(const std::string &dir)
{
    const WavSpec spec{44100, 2, 16, 44100 * 2};
    const std::string wav = dir + "/place.wav";
    recording_test::writeWav(wav, spec);
    // The temporary file taken away after the check (another program, a
    // sweep): no empty file is made and named.
    {
        QtFlacRecordingEncoder encoder;
        encoder.setBeforePlaceForTests([](const std::string &temp) { fs::remove(pathFromUtf8(temp)); });
        const std::string flac = dir + "/place-vanished.flac";
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && run.result.error.find("could not be flushed") != std::string::npos,
              "temporary file vanished: refused at the flush (" + run.result.error + ")");
        check(!exists(flac), "temporary file vanished: nothing under the target's name");
        check(noTempBeside(flac), "temporary file vanished: no temporary file made either");
    }
    // The temporary file changed after the check: refused.
    {
        QtFlacRecordingEncoder encoder;
        encoder.setBeforePlaceForTests([](const std::string &temp) {
            fs::resize_file(pathFromUtf8(temp), fs::file_size(pathFromUtf8(temp)) / 2);
        });
        const std::string flac = dir + "/place-changed.flac";
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && run.result.error.find("changed after it was checked") != std::string::npos,
              "temporary file changed: refused (" + run.result.error + ")");
        check(!exists(flac) && noTempBeside(flac), "temporary file changed: nothing named, nothing left");
    }
    // A file appears at the target after the last look, right before the
    // rename: the rename does not replace it.
    {
        QtFlacRecordingEncoder encoder;
        const std::string flac = dir + "/place-appeared.flac";
        encoder.setBeforeRenameForTests([&flac](const std::string &) {
            std::ofstream(pathFromUtf8(flac)) << "someone else's file";
        });
        const Run run = encode(encoder, wav, flac);
        check(!run.result.encoded && run.result.error.find("is not replaced") != std::string::npos,
              "target appeared before the rename: refused (" + run.result.error + ")");
        check(readAll(flac) == "someone else's file", "target appeared before the rename: it is not replaced");
        check(noTempBeside(flac), "target appeared before the rename: the temporary file is taken away");
    }
}

// The check is what makes a FLAC count: a damaged one never gets the
// target's name.
void damaged(const std::string &dir)
{
    const WavSpec spec{44100, 2, 16, 44100 * 4};
    const std::string wav = dir + "/damage.wav";
    recording_test::writeWav(wav, spec);
    const auto run = [&](const std::string &label, const std::function<void(const std::string &)> &damage) {
        QtFlacRecordingEncoder encoder(5000);
        encoder.setBeforeCheckForTests(damage);
        const std::string flac = dir + "/damage-" + label + ".flac";
        const Run r = encode(encoder, wav, flac);
        check(!r.result.encoded && !r.result.cancelled && !r.result.error.empty(),
              label + ": the damaged FLAC is refused (" + r.result.error + ")");
        check(!exists(flac), label + ": nothing under the target's name");
        check(noTempBeside(flac), label + ": the damaged temporary file is taken away");
    };
    // The second half of the file gone.
    run("cut", [](const std::string &temp) {
        const auto size = fs::file_size(pathFromUtf8(temp));
        fs::resize_file(pathFromUtf8(temp), size / 2);
    });
    // Bytes in the middle of the audio changed, the size kept.
    run("changed", [](const std::string &temp) {
        std::fstream file(pathFromUtf8(temp), std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(static_cast<std::streamoff>(fs::file_size(pathFromUtf8(temp)) / 2));
        file.write("\x12\x34\x56\x78\x9a\xbc\xde\xf0", 8);
    });
}

// A temporary file that cannot be taken away after a failure is said
// with its path: here a folder with a file in it is under its name by the
// time the check runs.
void leftovers(const std::string &dir)
{
    const WavSpec spec{44100, 2, 16, 44100};
    const std::string wav = dir + "/leftover.wav";
    recording_test::writeWav(wav, spec);
    QtFlacRecordingEncoder encoder(5000);
    std::string temp;
    encoder.setBeforeCheckForTests([&temp](const std::string &path) {
        temp = path;
        fs::remove(pathFromUtf8(path));
        fs::create_directory(pathFromUtf8(path));
        std::ofstream(pathFromUtf8(path) / "in the way") << "x";
    });
    const std::string flac = dir + "/leftover.flac";
    const Run run = encode(encoder, wav, flac);
    check(!run.result.encoded && !run.result.cancelled, "a folder in the temporary file's place: not encoded");
    check(!temp.empty() && run.result.leftBehind == temp,
          "and what is under the temporary name is reported as left behind: \"" + run.result.leftBehind + "\"");
    check(fs::is_directory(pathFromUtf8(temp)) && !exists(flac), "the folder is left as it is, no FLAC");
    fs::remove_all(pathFromUtf8(temp));
    // Nothing left: nothing said.
    QtFlacRecordingEncoder plain(5000);
    plain.setBeforeCheckForTests([](const std::string &path) { fs::resize_file(pathFromUtf8(path), 10); });
    const Run removed = encode(plain, wav, dir + "/leftover-removed.flac");
    check(!removed.result.encoded && removed.result.leftBehind.empty() && noTempBeside(dir + "/leftover-removed.flac"),
          "a temporary file that could be removed: nothing reported left (" + removed.result.leftBehind + ")");
}

void cancels(const std::string &dir)
{
    const WavSpec spec{48000, 2, 16, 48000 * 20};
    const std::string wav = dir + "/cancel.wav";
    recording_test::writeWav(wav, spec);
    // While encoding (the first 0.6 of the progress) and while checking.
    for (const double at : {0.2, 0.8}) {
        const std::string label = "cancel at " + std::to_string(at);
        const std::string flac = dir + "/cancel-" + std::to_string(static_cast<int>(at * 10)) + ".flac";
        QtFlacRecordingEncoder encoder;
        application::CancellationToken token;
        const Run run = encode(encoder, wav, flac, token, at);
        check(run.result.cancelled && !run.result.encoded && run.result.error.empty(),
              label + ": the answer is cancelled (" + run.result.error + ")");
        check(!run.progress.empty() && run.progress.back() < 1.0, label + ": stopped before the end");
        check(!exists(flac), label + ": no FLAC");
        check(noTempBeside(flac), label + ": no temporary file left");
    }
}

// The check's decoder started and silent: Qt Multimedia's start race
// (qt_decoder_start.hpp), made here by not starting it. An attempt that
// gave nothing is started again; one that never gives anything ends at
// the stall timeout, and a cancel stays a cancel.
void silentCheckStarts(const std::string &dir)
{
    namespace decoder_start = infrastructure::audio::decoder_start;
    // Back to decoders that start, whichever way the case ends.
    struct Silence
    {
        explicit Silence(int attempts) { decoder_start::setSilentAttemptsForTesting(attempts, 100); }
        ~Silence() { decoder_start::setSilentAttemptsForTesting(0); }
        Silence(const Silence &) = delete;
        Silence &operator=(const Silence &) = delete;
    };
    const WavSpec spec{44100, 2, 16, 44100 * 3};
    const std::string wav = dir + "/silent-start.wav";
    recording_test::writeWav(wav, spec);

    // None silent, one, two: the check reads the whole file all the same.
    for (const int silent : {0, 1, 2}) {
        const std::string label = "check started silent " + std::to_string(silent) + " time(s)";
        const std::string flac = dir + "/silent-start-" + std::to_string(silent) + ".flac";
        Run run;
        {
            const Silence silence(silent);
            QtFlacRecordingEncoder encoder(5000);
            run = encode(encoder, wav, flac);
        }
        check(run.result.encoded && run.result.error.empty(), label + ": encoded (" + run.result.error + ")");
        check(run.result.framesVerified == spec.frames,
              label + ": every frame was checked (" + std::to_string(run.result.framesVerified) + ")");
        check(exists(flac) && noTempBeside(flac), label + ": the FLAC has its name, no temporary file");
        check(recording_test::compareWithSignal(recording_test::decodeAll(flac), spec).empty(),
              label + ": the FLAC decodes to the signal");
    }

    // Every attempt silent: refused at the stall timeout of the last one,
    // not hung, and nothing named.
    {
        const std::string flac = dir + "/silent-start-all.flac";
        constexpr int StallMs = 1500;
        Run run;
        qint64 checkMs = -1;
        {
            const Silence silence(decoder_start::Attempts);
            QtFlacRecordingEncoder encoder(StallMs);
            QElapsedTimer timer;
            encoder.setBeforeCheckForTests([&timer](const std::string &) { timer.start(); });
            run = encode(encoder, wav, flac);
            checkMs = timer.isValid() ? timer.elapsed() : -1;
        }
        check(!run.result.encoded && !run.result.cancelled
                  && run.result.error.find("the check of the encoded file gave no sign of progress for "
                                           + std::to_string(StallMs) + " ms")
                      != std::string::npos,
              "check silent every time: refused as a stall (" + run.result.error + ")");
        check(run.result.framesVerified == 0, "check silent every time: nothing verified");
        // Two waits of 100 ms, then the stall timeout.
        check(checkMs >= StallMs && checkMs < StallMs + 3000,
              "check silent every time: ended after the stall timeout, in " + std::to_string(checkMs) + " ms");
        check(!exists(flac) && noTempBeside(flac), "check silent every time: no FLAC, no temporary file");
    }

    // Cancelled while the first attempt is silent: a cancel, long before
    // the stall timeout, and nothing is left behind.
    {
        const std::string flac = dir + "/silent-start-cancel.flac";
        application::CancellationToken token;
        Run run;
        qint64 checkMs = -1;
        {
            const Silence silence(decoder_start::Attempts);
            QtFlacRecordingEncoder encoder(5000);
            QElapsedTimer timer;
            encoder.setBeforeCheckForTests([&timer, token](const std::string &) mutable {
                timer.start();
                token.cancel();
            });
            run = encode(encoder, wav, flac, token);
            checkMs = timer.isValid() ? timer.elapsed() : -1;
        }
        check(run.result.cancelled && !run.result.encoded && run.result.error.empty(),
              "cancel during a silent check: the answer is cancelled (" + run.result.error + ")");
        // The cancel poll answers in tens of milliseconds; the bound is
        // wide for a loaded machine and still far below the stall timeout.
        check(checkMs >= 0 && checkMs < 2000,
              "cancel during a silent check: within the cancel poll, in " + std::to_string(checkMs) + " ms");
        check(!exists(flac) && noTempBeside(flac), "cancel during a silent check: no FLAC, no temporary file");
    }
}

// The encoder in a worker thread with no event loop of its own running,
// the way the app calls it.
void workerThread(const std::string &dir)
{
    const WavSpec spec{44100, 2, 16, 44100 * 2};
    const std::string wav = dir + "/thread.wav";
    const std::string flac = dir + "/thread.flac";
    recording_test::writeWav(wav, spec);
    application::RecordingEncodeResult result;
    QThread *thread = QThread::create([&]() {
        QtFlacRecordingEncoder encoder;
        result = encodeAndPlace(encoder, wav, flac, {}).result;
    });
    thread->start();
    // The main thread's loop runs meanwhile, as the GUI's would.
    QEventLoop loop;
    QObject::connect(thread, &QThread::finished, &loop, &QEventLoop::quit);
    if (!thread->isFinished()) {
        loop.exec();
    }
    thread->wait();
    delete thread;
    check(result.encoded, "worker thread: encoded (" + result.error + ")");
    check(recording_test::compareWithSignal(recording_test::decodeAll(flac), spec).empty(),
          "worker thread: the FLAC decodes to the signal");
}

// The process's peak memory so far, in bytes.
std::uint64_t peakMemory()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        return counters.PeakWorkingSetSize;
    }
    return 0;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
#if defined(__APPLE__)
    return static_cast<std::uint64_t>(usage.ru_maxrss);
#else
    return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
#endif
#endif
}

void longRecording(const std::string &dir, int minutes)
{
    const WavSpec spec{44100, 2, 16, static_cast<std::uint64_t>(44100) * 60 * static_cast<std::uint64_t>(minutes)};
    const std::string wav = dir + "/long.wav";
    const std::string flac = dir + "/long.flac";
    if (!recording_test::writeWav(wav, spec)) {
        check(false, "long: the test could not write its WAV");
        return;
    }
    const std::uint64_t wavBytes = spec.frames * 4;
    const std::uint64_t before = peakMemory();
    QElapsedTimer timer;
    timer.start();
    double encodedAt = 0.0;
    qint64 encodingMs = 0;
    application::RecordingEncodeOptions options;
    options.progress = [&](double p) {
        if (encodedAt < 0.6 && p >= 0.6) {
            encodingMs = timer.elapsed();
        }
        encodedAt = p;
    };
    QtFlacRecordingEncoder encoder;
    const auto result = encodeAndPlace(encoder, wav, flac, options).result;
    const qint64 totalMs = timer.elapsed();
    const std::uint64_t after = peakMemory();
    check(result.encoded, "long: encoded (" + result.error + ")");
    check(result.framesVerified == spec.frames, "long: every frame checked");
    const std::uint64_t grew = after > before ? after - before : 0;
    std::cout << "long: " << minutes << " min stereo 16 bit WAV of " << wavBytes / 1000000 << " MB, FLAC of "
              << fs::file_size(pathFromUtf8(flac)) / 1000000 << " MB; encoding " << encodingMs << " ms, with the check "
              << totalMs << " ms; peak memory grew by " << grew / 1000000 << " MB\n";
    check(before > 0 && after > 0, "long: the peak memory can be read on this platform");
    check(grew < wavBytes / 4, "long: peak memory grew by " + std::to_string(grew / 1000000) + " MB, not by a part of the "
                                   + std::to_string(wavBytes / 1000000) + " MB WAV");
    fs::remove(pathFromUtf8(wav));
    fs::remove(pathFromUtf8(flac));
}


// The FLAC frames of a file, found the way a decoder finds them: a sync
// code and a header whose CRC-8 is right. Used to damage a file at a place
// the test knows.
std::uint8_t flacCrc8(const std::uint8_t *p, std::size_t n)
{
    std::uint8_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint8_t>((crc & 0x80) != 0 ? (crc << 1) ^ 0x07 : crc << 1);
        }
    }
    return crc;
}

struct FrameHeader
{
    std::size_t offset = 0;
    std::size_t length = 0;
};

// The first frame header at or after `from`.
std::optional<FrameHeader> frameHeaderFrom(const std::string &bytes, std::size_t from)
{
    const auto *b = reinterpret_cast<const std::uint8_t *>(bytes.data());
    for (std::size_t i = from; i + 6 < bytes.size(); ++i) {
        if (b[i] != 0xFF || (b[i + 1] & 0xFE) != 0xF8) {
            continue;
        }
        const int sizeCode = b[i + 2] >> 4;
        const int rateCode = b[i + 2] & 0x0F;
        const int channelCode = b[i + 3] >> 4;
        const int depthCode = (b[i + 3] >> 1) & 0x07;
        if (sizeCode == 0 || rateCode == 15 || channelCode > 10 || depthCode == 3 || (b[i + 3] & 1) != 0) {
            continue;
        }
        std::size_t pos = i + 4;
        const std::uint8_t lead = b[pos];
        const std::size_t numberBytes = lead < 0x80 ? 1
            : (lead & 0xE0) == 0xC0                 ? 2
            : (lead & 0xF0) == 0xE0                 ? 3
            : (lead & 0xF8) == 0xF0                 ? 4
            : (lead & 0xFC) == 0xF8                 ? 5
            : (lead & 0xFE) == 0xFC                 ? 6
            : lead == 0xFE                          ? 7
                                                    : 0;
        if (numberBytes == 0) {
            continue;
        }
        pos += numberBytes;
        pos += sizeCode == 6 ? 1 : sizeCode == 7 ? 2 : 0;
        pos += rateCode == 12 ? 1 : (rateCode == 13 || rateCode == 14) ? 2 : 0;
        if (pos >= bytes.size() || flacCrc8(b + i, pos - i) != b[pos]) {
            continue;
        }
        return FrameHeader{i, pos + 1 - i};
    }
    return std::nullopt;
}

// Where the frames start: after "fLaC" and the metadata blocks.
std::optional<std::size_t> firstFrameOffset(const std::string &bytes)
{
    if (bytes.size() < 8 || bytes.compare(0, 4, "fLaC") != 0) {
        return std::nullopt;
    }
    std::size_t pos = 4;
    for (;;) {
        if (pos + 4 > bytes.size()) {
            return std::nullopt;
        }
        const auto *b = reinterpret_cast<const std::uint8_t *>(bytes.data()) + pos;
        const std::size_t length = (std::size_t{b[1]} << 16) | (std::size_t{b[2]} << 8) | b[3];
        pos += 4 + length;
        if ((b[0] & 0x80) != 0) {
            return pos;
        }
    }
}

void writeAll(const std::string &path, const std::string &bytes)
{
    std::ofstream out(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Damage the decoder notices for itself: the padding bit of the first
// subframe of the first frame past the middle set, which no FLAC has. The
// frame's header, and so the place of every frame, stays as it was.
bool breakFrameInTheMiddle(const std::string &path)
{
    std::string bytes = readAll(path);
    const std::optional<FrameHeader> frame = frameHeaderFrom(bytes, bytes.size() / 2);
    if (!frame || frame->offset + frame->length >= bytes.size()) {
        return false;
    }
    bytes[frame->offset + frame->length] = static_cast<char>(bytes[frame->offset + frame->length] | 0x80);
    writeAll(path, bytes);
    return true;
}

// The file cut right before the first frame past the middle: whole frames
// only, fewer of them.
bool cutAtFrameInTheMiddle(const std::string &path)
{
    const std::string bytes = readAll(path);
    const std::optional<FrameHeader> frame = frameHeaderFrom(bytes, bytes.size() / 2);
    if (!frame) {
        return false;
    }
    fs::resize_file(pathFromUtf8(path), frame->offset);
    return true;
}

// The file's frames once more after its end: a whole second copy of the
// audio.
bool appendTheAudioAgain(const std::string &path)
{
    const std::string bytes = readAll(path);
    const std::optional<std::size_t> first = firstFrameOffset(bytes);
    if (!first || *first >= bytes.size()) {
        return false;
    }
    writeAll(path, bytes + bytes.substr(*first));
    return true;
}

// Damaged after the encoding at a known place: each is refused with what
// is wrong with it. Through QAudioDecoder the damaged packet is refused
// for whatever reason it gives; through FfmpegAudioReader as damaged.
void damagedAtKnownPlaces(const std::string &dir, bool throughReader)
{
    const WavSpec spec{44100, 2, 16, 44100 * 4};
    const std::string wav = dir + "/known-damage.wav";
    recording_test::writeWav(wav, spec);
    const auto refused = [&](const std::string &label, const std::function<bool(const std::string &)> &damage,
                             const std::string &reason) {
        QtFlacRecordingEncoder encoder(5000);
        bool found = false;
        encoder.setBeforeCheckForTests([&](const std::string &temp) {
            found = damage(temp);
            // STREAMINFO's MD5 is of the recording either way: the
            // decoding has to find it.
        });
        const std::string flac = dir + "/known-damage-" + label + ".flac";
        const Run run = encode(encoder, wav, flac);
        check(found, label + ": the test found the place to damage");
        check(!run.result.encoded && !run.result.cancelled, label + ": refused (" + run.result.error + ")");
        check(reason.empty() || run.result.error.find(reason) != std::string::npos,
              label + ": the reason says \"" + reason + "\": " + run.result.error);
        check(!exists(flac) && noTempBeside(flac), label + ": nothing under the target's name, no temporary file");
    };
    refused("packet", breakFrameInTheMiddle,
            throughReader ? "the encoded file is damaged: the decoder left out " : "");
    refused("cut-at-frame", cutAtFrameInTheMiddle, "frames of the recording's " + std::to_string(spec.frames));
    refused("audio-twice", appendTheAudioAgain, "the encoded file holds more audio than the recording");
}

#ifdef SEABASS_HAVE_FFMPEG_DECODER
using infrastructure::audio::FfmpegAudioReader;

// A FLAC frame's CRC-16, over the whole frame before it.
std::uint16_t flacCrc16(const std::uint8_t *p, std::size_t n)
{
    std::uint16_t crc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= static_cast<std::uint16_t>(p[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint16_t>((crc & 0x8000) != 0 ? (crc << 1) ^ 0x8005 : crc << 1);
        }
    }
    return crc;
}

// The check through one decoder or the other until the end of the scope,
// whichever way the scope ends.
class CheckThrough
{
public:
    explicit CheckThrough(bool reader)
        : m_was(infrastructure::audio::ownDecoderInUse())
    {
        infrastructure::audio::setOwnDecoderInUseForTesting(reader);
    }
    ~CheckThrough() { infrastructure::audio::setOwnDecoderInUseForTesting(m_was); }
    CheckThrough(const CheckThrough &) = delete;
    CheckThrough &operator=(const CheckThrough &) = delete;

private:
    bool m_was;
};

// Samples for a FLAC written by hand, interleaved: full scale both ways,
// zero, one and minus one, the values next to full scale and some with
// odd lowest bits first, then noise over the whole range.
std::vector<std::int32_t> handSamples(int bits, int channels, std::uint64_t frames)
{
    const std::int64_t max = (std::int64_t{1} << (bits - 1)) - 1;
    const std::int64_t min = -max - 1;
    const std::vector<std::int64_t> edges = {min, max, 0, 1, -1, min + 1, max - 1, 3, -3,
                                             0x55555555 & max, -(0x2AAAAAAB & max), max, min};
    std::vector<std::int32_t> out;
    std::uint64_t x = 0x243F6A8885A308D3ULL;
    const std::uint64_t range = std::uint64_t{1} << bits;
    for (std::uint64_t i = 0; i < frames * static_cast<std::uint64_t>(channels); ++i) {
        std::int64_t value = 0;
        if (i < edges.size()) {
            value = edges[i];
        } else {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            value = static_cast<std::int64_t>(x % range) + min;
        }
        out.push_back(static_cast<std::int32_t>(value));
    }
    return out;
}

// A FLAC of `samples` written byte by byte, so that what a decoder must
// give is known without any encoder: STREAMINFO without an MD5, then
// frames of 1024 samples (the last one shorter) whose subframes are
// VERBATIM, every channel on its own, at 44.1 kHz. STREAMINFO says `bits`;
// the frames say `frameBits` and hold samples of that width, which is
// `bits` unless a test wants the two to disagree.
bool writeHandFlac(const std::string &path, int bits, int channels, const std::vector<std::int32_t> &samples,
                   int frameBits = 0)
{
    if (frameBits == 0) {
        frameBits = bits;
    }
    constexpr std::uint64_t Rate = 44100;
    constexpr std::uint64_t Block = 1024;
    const std::uint64_t frames = samples.size() / static_cast<std::size_t>(channels);
    if (frames == 0 || (frames + Block - 1) / Block > 127) {
        return false;
    }
    std::vector<std::uint8_t> out = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
    const auto put = [&out](std::uint64_t value, int bytes) {
        for (int b = bytes - 1; b >= 0; --b) {
            out.push_back(static_cast<std::uint8_t>((value >> (8 * b)) & 0xFF));
        }
    };
    put(Block, 2);
    put(Block, 2);
    put(0, 3);
    put(0, 3);
    put((Rate << 44) | (static_cast<std::uint64_t>(channels - 1) << 41) | (static_cast<std::uint64_t>(bits - 1) << 36)
            | frames,
        8);
    put(0, 8);
    put(0, 8);
    // The sample size from its code for 16 and 24 bit; for 32 bit "as
    // STREAMINFO says": the frame's own code for 32 bit is newer than
    // some decoders.
    const int depthCode = frameBits == 16 ? 4 : frameBits == 24 ? 6 : 0;
    std::uint64_t number = 0;
    for (std::uint64_t first = 0; first < frames; first += Block, ++number) {
        const std::uint64_t count = std::min(Block, frames - first);
        const std::size_t start = out.size();
        out.push_back(0xFF);
        out.push_back(0xF8);
        out.push_back(0x79);  // the block size at the end of the header (7), 44.1 kHz (9)
        out.push_back(static_cast<std::uint8_t>(((channels - 1) << 4) | (depthCode << 1)));
        out.push_back(static_cast<std::uint8_t>(number));  // under 128: one byte of UTF-8
        put(count - 1, 2);
        out.push_back(flacCrc8(out.data() + start, out.size() - start));
        for (int c = 0; c < channels; ++c) {
            out.push_back(0x02);  // VERBATIM, no wasted bits
            for (std::uint64_t f = first; f < first + count; ++f) {
                put(static_cast<std::uint32_t>(samples[f * static_cast<std::uint64_t>(channels) + static_cast<std::uint64_t>(c)]),
                    frameBits / 8);
            }
        }
        put(flacCrc16(out.data() + start, out.size() - start), 2);
    }
    std::ofstream file(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(file);
}

struct ReadBack
{
    std::string error;
    int rate = 0;
    int channels = 0;
    int bits = 0;
    bool steady = true;
    int damaged = 0;
    std::vector<std::int32_t> samples;
};

ReadBack readIntegers(const std::string &path)
{
    ReadBack back;
    FfmpegAudioReader reader(path);
    back.error = reader.error();
    if (!back.error.empty()) {
        return back;
    }
    while (const std::optional<FfmpegAudioReader::IntegerChunk> chunk = reader.nextIntegers()) {
        if (back.rate != 0
            && (chunk->sampleRate != back.rate || chunk->channels != back.channels || chunk->bitsPerSample != back.bits)) {
            back.steady = false;
        }
        back.rate = chunk->sampleRate;
        back.channels = chunk->channels;
        back.bits = chunk->bitsPerSample;
        back.samples.insert(back.samples.end(), chunk->samples,
                            chunk->samples + chunk->frames * static_cast<std::size_t>(chunk->channels));
    }
    back.error = reader.error();
    back.damaged = reader.damagedPackets();
    return back;
}

// The index of the first sample that is not the one wanted, or -1.
long long firstMismatch(const std::vector<std::int32_t> &got, const std::vector<std::int32_t> &want)
{
    if (got.size() != want.size()) {
        return static_cast<long long>(std::min(got.size(), want.size()));
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i] != want[i]) {
            return static_cast<long long>(i);
        }
    }
    return -1;
}

// FfmpegAudioReader's integers, against FLACs whose samples are known.
void readerIntegers(const std::string &dir)
{
    for (const int bits : {16, 24, 32}) {
        const std::string label = "the reader's integers, " + std::to_string(bits) + " bit";
        const std::string path = dir + "/hand-" + std::to_string(bits) + ".flac";
        const std::vector<std::int32_t> samples = handSamples(bits, 2, 1024 * 5 + 333);
        if (!writeHandFlac(path, bits, 2, samples)) {
            check(false, label + ": the test could not write its FLAC");
            continue;
        }
        const ReadBack back = readIntegers(path);
        const long long at = firstMismatch(back.samples, samples);
        const bool exact = back.error.empty() && back.damaged == 0 && back.rate == 44100 && back.channels == 2
            && back.bits == bits && back.steady && at < 0;
        // 32 bit FLAC is sure to decode from libavcodec 60 (FFmpeg 6) on;
        // the build takes 59.37 (5.1). Asked of the library loaded, which
        // need not be the one the headers were.
        const int lavcMajor = static_cast<int>(AV_VERSION_MAJOR(avcodec_version()));
        if (bits == 32 && lavcMajor < 60) {
            std::cout << "recording_encoder_test: 32 bit FLAC with lavc " << lavcMajor
                      << ": held to exact integers, an error or a damaged packet, never wrong samples without one\n";
            check(exact || !back.error.empty() || back.damaged > 0,
                  label + ": exact, or refused with an error or a damaged packet, never other samples without one ("
                      + back.error + ", " + std::to_string(back.damaged) + " damaged, first wrong at "
                      + std::to_string(at) + ")");
        } else {
            if (bits == 32) {
                std::cout << "recording_encoder_test: 32 bit FLAC with lavc " << lavcMajor
                          << ": held to exact integers\n";
            }
            check(back.error.empty() && back.damaged == 0, label + ": read without an error (" + back.error + ", "
                                                               + std::to_string(back.damaged) + " damaged)");
            check(back.rate == 44100 && back.channels == 2 && back.bits == bits && back.steady,
                  label + ": 44100 Hz, 2 channels, " + std::to_string(bits) + " bit, every frame ("
                      + std::to_string(back.rate) + ", " + std::to_string(back.channels) + ", "
                      + std::to_string(back.bits) + ")");
            check(at < 0, label + ": every sample as written, full scale and lowest bits included (first wrong at "
                              + std::to_string(at) + " of " + std::to_string(samples.size()) + ", read "
                              + std::to_string(back.samples.size()) + ")");
        }
        // next() is as it was: a 16 bit sample over 32768, a 24 bit one
        // shifted up by 8 over 2^31, both exact as floats.
        if (bits != 32) {
            FfmpegAudioReader reader(path);
            std::vector<float> floats;
            while (const std::optional<FfmpegAudioReader::Chunk> chunk = reader.next()) {
                floats.insert(floats.end(), chunk->samples,
                              chunk->samples + chunk->frames * static_cast<std::size_t>(chunk->channels));
            }
            bool same = reader.error().empty() && floats.size() == samples.size();
            const double scale = bits == 16 ? 32768.0 : 2147483648.0;
            const int up = bits == 16 ? 0 : 8;
            for (std::size_t i = 0; same && i < samples.size(); ++i) {
                const auto wide = static_cast<std::int32_t>(static_cast<std::uint32_t>(samples[i]) << up);
                same = floats[i] == static_cast<float>(wide / scale);
            }
            check(same, label + ": next() gives the same samples as floats as before");
        }
    }
    // A FLAC the encoder wrote, 16 and 24 bit: the signal, integer for
    // integer.
    for (const int bits : {16, 24}) {
        const WavSpec spec{48000, 2, bits, 48000 + 17};
        const std::string label = "the reader's integers of an encoded " + std::to_string(bits) + " bit FLAC";
        const std::string wav = dir + "/reader-" + std::to_string(bits) + ".wav";
        const std::string flac = dir + "/reader-" + std::to_string(bits) + ".flac";
        recording_test::writeWav(wav, spec);
        QtFlacRecordingEncoder encoder;
        const Run run = encode(encoder, wav, flac);
        check(run.result.encoded, label + ": encoded (" + run.result.error + ")");
        std::vector<std::int32_t> want;
        for (std::uint64_t f = 0; f < spec.frames; ++f) {
            for (int c = 0; c < spec.channels; ++c) {
                want.push_back(recording_test::signalSample(f, c, bits, spec.rate));
            }
        }
        const ReadBack back = readIntegers(flac);
        check(back.error.empty() && back.damaged == 0 && back.bits == bits && back.steady,
              label + ": read at " + std::to_string(bits) + " bit without an error (" + back.error + ")");
        check(firstMismatch(back.samples, want) < 0, label + ": the signal, every sample");
    }
    // A decoder whose integers are not known to sit at the top of their
    // sample: refused for what it is, not read. A mu-law WAV (decoded to
    // 16 bit integers), written by hand.
    {
        const std::string path = dir + "/mu-law.wav";
        {
            std::ofstream out(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
            const std::uint32_t dataBytes = 8000;
            out.write("RIFF", 4);
            recording_test::put32(out, 4 + 8 + 16 + 8 + dataBytes);
            out.write("WAVEfmt ", 8);
            recording_test::put32(out, 16);
            recording_test::put16(out, 7);  // mu-law
            recording_test::put16(out, 1);
            recording_test::put32(out, 8000);
            recording_test::put32(out, 8000);
            recording_test::put16(out, 1);
            recording_test::put16(out, 8);
            out.write("data", 4);
            recording_test::put32(out, dataBytes);
            for (std::uint32_t i = 0; i < dataBytes; ++i) {
                out.put(static_cast<char>(i * 37 % 256));
            }
        }
        const ReadBack back = readIntegers(path);
        check(back.samples.empty() && back.error.find("is not one whose integers this reads") != std::string::npos,
              "a mu-law WAV: nextIntegers() refuses its decoder (" + back.error + ", "
                  + std::to_string(back.samples.size()) + " samples)");
    }
    // A hand-made FLAC put in the place of what the encoder wrote for a
    // 24 bit stereo recording at 44.1 kHz of the FLAC's length. Each case
    // writes its own FLAC first, and is a FAILED line if it cannot.
    const auto inPlaceOfTheEncoded = [&dir](const std::string &label, int bits, int frameBits) {
        Run run;
        const WavSpec spec{44100, 2, 24, 1024 * 5 + 333};
        const std::string wav = dir + "/" + label + ".wav";
        const std::string hand = dir + "/" + label + "-hand.flac";
        if (!recording_test::writeWav(wav, spec)
            || !writeHandFlac(hand, bits, 2, handSamples(frameBits, 2, spec.frames), frameBits)) {
            check(false, label + ": the test could not write its WAV and its FLAC");
            run.result.encoded = true;  // not a refusal: the checks below fail too
            return run;
        }
        QtFlacRecordingEncoder encoder(5000);
        encoder.setBeforeCheckForTests([&hand](const std::string &temp) { copyOver(hand, temp); });
        const std::string flac = dir + "/" + label + ".flac";
        run = encode(encoder, wav, flac);
        check(!exists(flac) && noTempBeside(flac), label + ": nothing named, no temporary file");
        return run;
    };
    // 32 bit: refused by the STREAMINFO check (verifyTemp), which compares
    // its depth with the recording's before anything is decoded. The
    // reader never sees it.
    {
        const Run run = inPlaceOfTheEncoded("thirty-two", 32, 32);
        check(!run.result.encoded && !run.result.cancelled
                  && run.result.error.find("the encoder wrote 32 bit") != std::string::npos,
              "a 32 bit FLAC for a 24 bit recording: refused by the STREAMINFO check (" + run.result.error + ")");
    }
    // STREAMINFO says the recording's 24 bit (rate, channels and length
    // the recording's too, no MD5) and every frame says 16 bit: past the
    // STREAMINFO check, refused by the decoding. FFmpeg's FLAC decoder
    // refuses a frame whose depth is not the stream's ("switching bps
    // mid-stream is not supported", AVERROR_INVALIDDATA), which the reader
    // counts as a damaged packet: so the reason is damage (with lavc
    // 60.31: "left out 6 packets", every frame of the file). The check's own
    // depth branch (a chunk of another bit depth than the recording's) and
    // its "full precision" branch are not reached through FFmpeg's FLAC
    // decoder: it never hands out frames of another depth than the
    // stream's, and the recording is 16 or 24 bit. They stay as defences;
    // either reason is accepted here.
    {
        const Run run = inPlaceOfTheEncoded("depth-in-frames", 24, 16);
        const std::string &why = run.result.error;
        check(!run.result.encoded && !run.result.cancelled
                  && (why.find("the encoded file is damaged: the decoder left out ") != std::string::npos
                      || why.find("the encoded file decodes to 16 bit samples, not the recording's 24 bit")
                          != std::string::npos),
              "frames of 16 bit under a 24 bit STREAMINFO: refused as damaged or for their depth (" + why + ")");
    }
}

// The stall timeout and the cancel inside the reader's reads, made by the
// test hook the reader's `interrupted` calls.
void readerStallAndCancel(const std::string &dir)
{
    const WavSpec spec{48000, 2, 16, 48000 * 5};
    const std::string wav = dir + "/reader-stall.wav";
    recording_test::writeWav(wav, spec);
    // A read made slower than the stall timeout once the check has
    // compared its first frames: a stall, at about the timeout.
    {
        constexpr int StallMs = 1500;
        const std::string flac = dir + "/reader-stall.flac";
        QtFlacRecordingEncoder encoder(StallMs);
        double lastProgress = 0.0;
        bool slowed = false;
        QElapsedTimer timer;
        encoder.setBeforeCheckForTests([&timer](const std::string &) { timer.start(); });
        encoder.setDuringCheckReadForTests([&]() {
            if (!slowed && lastProgress > application::RecordingEncodingShare) {
                slowed = true;
                QThread::msleep(StallMs + 200);
            }
        });
        application::RecordingEncodeOptions options;
        options.progress = [&lastProgress](double p) { lastProgress = p; };
        const Run run = encodeAndPlace(encoder, wav, flac, options);
        const qint64 checkMs = timer.isValid() ? timer.elapsed() : -1;
        check(slowed, "a slow read in the check: the read was made slow");
        check(!run.result.encoded && !run.result.cancelled
                  && run.result.error.find("the check of the encoded file gave no sign of progress for "
                                           + std::to_string(StallMs) + " ms")
                      != std::string::npos,
              "a slow read in the check: refused as a stall (" + run.result.error + ")");
        check(checkMs >= StallMs && checkMs < StallMs + 3000,
              "a slow read in the check: ended at the stall timeout, in " + std::to_string(checkMs) + " ms");
        check(!exists(flac) && noTempBeside(flac), "a slow read in the check: no FLAC, no temporary file");
    }
    // A cancel while the reader reads: a cancel, and nothing is compared
    // or reported after it, although the read had what it asked for.
    {
        const std::string flac = dir + "/reader-cancel.flac";
        QtFlacRecordingEncoder encoder(10000);
        application::CancellationToken token;
        double lastProgress = 0.0;
        int reportsAfterCancel = 0;
        bool cancelled = false;
        encoder.setDuringCheckReadForTests([&]() {
            if (!cancelled && lastProgress > application::RecordingEncodingShare) {
                cancelled = true;
                token.cancel();
            }
        });
        application::RecordingEncodeOptions options;
        options.cancel = token;
        options.progress = [&](double p) {
            if (cancelled) {
                ++reportsAfterCancel;
            }
            lastProgress = p;
        };
        const application::RecordingEncodeResult result = encodeAndPlace(encoder, wav, flac, options).result;
        check(cancelled, "a cancel during a read of the check: the cancel was given during a read");
        check(result.cancelled && !result.encoded && result.error.empty(),
              "a cancel during a read of the check: the answer is cancelled (" + result.error + ")");
        check(reportsAfterCancel == 0, "a cancel during a read of the check: nothing compared after it ("
                                           + std::to_string(reportsAfterCancel) + " reports)");
        check(!exists(flac) && noTempBeside(flac), "a cancel during a read of the check: no FLAC, no temporary file");
    }
}
#endif

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: recording_encoder_test SCRATCH_DIR [--long [MINUTES]]\n";
        return 2;
    }
    if (!QtFlacRecordingEncoder::encodingAvailable()) {
        std::cerr << "FAILED: no FLAC encoding and decoding backend\n";
        return 1;
    }
    const QStringList args = QCoreApplication::arguments();
    const QString scratchRoot = args.at(1);
    QDir().mkpath(scratchRoot);
    // A name outside ASCII, as recordings and folders have.
    QTemporaryDir scratch(scratchRoot + QStringLiteral("/recording-encoder-éß-XXXXXX"));
    if (!scratch.isValid()) {
        std::cerr << "FAILED: no scratch directory\n";
        return 1;
    }
    const std::string dir = QDir(scratch.path()).absolutePath().toStdString();
    if (args.size() >= 3 && args.at(2) == QStringLiteral("--long")) {
        const int minutes = args.size() >= 4 ? args.at(3).toInt() : 10;
        longRecording(dir, minutes > 0 ? minutes : 10);
    } else {
        // What does not go as far as the check, or does not depend on how
        // it decodes: once, with the build's own choice.
        refusals(dir);
        trailingBytes(dir);
        headerReadings(dir);
        overFourGigabytes(dir);
        temporaryNames(dir);
        placement(dir);
        // What goes through the check: through each decoder this build
        // has, each in a folder of its own (the targets have the same
        // names).
        const auto throughTheCheck = [](const std::string &in, bool throughReader) {
            QDir().mkpath(QString::fromStdString(in));
            formats(in);
            twentyFourBit(in);
            unfinishedHeaders(in);
            trailingBytesWithoutASize(in);
            comparisonAlone(in);
            damaged(in);
            damagedAtKnownPlaces(in, throughReader);
            leftovers(in);
            cancels(in);
            workerThread(in);
        };
#ifdef SEABASS_HAVE_FFMPEG_DECODER
        check(infrastructure::audio::ownDecoderInUse(), "this build checks through FfmpegAudioReader unless told not to");
        std::cout << "recording_encoder_test: the check runs through FfmpegAudioReader ("
                  << FfmpegAudioReader::libraryVersion() << ") and through QAudioDecoder\n";
        {
            const CheckThrough reader(true);
            checkPath = "[through FfmpegAudioReader] ";
            throughTheCheck(dir + "/reader", true);
            readerIntegers(dir + "/reader");
            readerStallAndCancel(dir + "/reader");
        }
        {
            const CheckThrough qt(false);
            checkPath = "[through QAudioDecoder] ";
            throughTheCheck(dir + "/qt", false);
            // Qt Multimedia's start race: QAudioDecoder's only.
            silentCheckStarts(dir + "/qt");
        }
        checkPath.clear();
        check(infrastructure::audio::ownDecoderInUse(), "the check is through FfmpegAudioReader again afterwards");
#else
        std::cout << "recording_encoder_test: this build has no FfmpegAudioReader (no SEABASS_HAVE_FFMPEG_DECODER): "
                     "the check runs through QAudioDecoder only, and the reader's own cases are not built\n";
        checkPath = "[through QAudioDecoder] ";
        throughTheCheck(dir + "/qt", false);
        silentCheckStarts(dir + "/qt");
        checkPath.clear();
#endif
    }
    if (failures > 0) {
        std::cerr << failures << " check(s) FAILED\n";
        return 1;
    }
    std::cout << "recording_encoder_test: all checks passed\n";
    return 0;
}
