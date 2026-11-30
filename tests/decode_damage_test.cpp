// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Seabass says of a track whose audio file is damaged: the rule and
// its words (gui/edit/damaged_audio.hpp), what the analysis decoder counts
// of its decode (FfmpegPcmSource::decodeDamage()), and the analysis of one
// file carrying it (analyseSourceForImport()). The FLACs are made here,
// byte by byte (hand_flac.hpp): 40 s of a kick at 120 BPM, then
//
//   intact:      as written;
//   middle:      frame 1000 of 1723 (23.2 s) broken, sound after it;
//   cut:         cut before frame 800 (18.6 s), STREAMINFO still saying
//                the whole 40 s;
//   last frame:  the last frame broken, nothing after it.
//
// 1. The rule on its own, by numbers: damage with audio after it is said
//    with its place; damage at the very end alone is not; a decode short
//    of an exact length, or stopped on an error, is said with where it
//    ended; one short of an estimate is not; no rate, nothing.
// 2. The words and the counted note, to the letter, singular and plural.
// 3. Through the decoder: nothing before the last read; then the counts
//    and places of each file, and the rule's answer: middle says damaged
//    at 0:23, cut says unreadable from 0:18, intact and last frame say
//    nothing.
// 4. Through the analysis of one file (the app's own decoder): each file
//    is analysed as before, a grid for the intact one and the middle one,
//    and the result carries what 3 said.
// 4b. A 72 s FLAC whose every other frame after 20.9 s is broken, more
//    than the decoder takes: the decoder gives up, what was read is
//    analysed with a grid and said unreadable from where it gave up; a
//    cancel as that decode ends is still a cancel.
// 5. A source that cannot tell (in memory, as Qt Multimedia's) is unknown.
// 6. MP3s made byte by byte: intact with and without a length header, a
//    cut last frame and a junk tail (each way) say nothing; one whose
//    second half is junk, its length an estimate, is said unreadable from
//    near where it ends. Whether a length is exact is printed, not
//    asserted: it is the demuxer's to say, and FFmpeg versions differ.
//
// Every check is a FAILED line and the exit code; nothing is skipped.

#include <QCoreApplication>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/pcm_source.hpp"
#include "gui/analysis_resources.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/track_import_analysis.hpp"
#include "hand_flac.hpp"
#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/ffmpeg_pcm_source.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "mp3_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using infrastructure::audio::DecodeDamage;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok      " : "FAILED  ") << what << "\n";
    if (!ok) {
        ++failures;
    }
}

constexpr double Seconds = 40.0;
constexpr std::size_t MiddleFrame = 1000;
constexpr std::size_t CutFrame = 800;
constexpr std::size_t GivenUpFrame = 900;

double frameSeconds(std::size_t frame)
{
    return static_cast<double>(frame * hand_flac::BlockFrames) / static_cast<double>(hand_flac::Rate);
}

DecodeDamage numbers(int packets, std::uint64_t first, std::uint64_t decoded, std::uint64_t stated, bool exact,
                     bool stopped = false)
{
    DecodeDamage d;
    d.sampleRate = 44100;
    d.damagedPackets = packets;
    d.firstDamageAtFrame = first;
    d.lastDamageAtFrame = first;
    d.decodedFrames = decoded;
    d.statedFrames = stated;
    d.statedExact = exact;
    d.stoppedOnError = stopped;
    return d;
}

void theRule()
{
    using gui::damagedAudioFrom;
    const std::uint64_t r = 44100;
    // A frame lost at 102 s of 336 s, the rest decoded: said at 102 s.
    {
        const auto said = damagedAudioFrom(numbers(1, 102 * r, 336 * r - 1024, 336 * r, true));
        check(said && said->damagedAtSeconds && std::abs(*said->damagedAtSeconds - 102.0) < 1e-9
                  && !said->unreadableFromSeconds,
              "rule: damage with audio after it is said, at its place");
    }
    // Damage with less than the threshold after it: a cut last frame.
    {
        const std::uint64_t after = static_cast<std::uint64_t>(gui::DamagedAudioFollowedBySeconds * 44100.0) - 1;
        check(!damagedAudioFrom(numbers(2, 300 * r, 300 * r + after, 300 * r + after, true)),
              "rule: damage at the very end alone says nothing");
    }
    // Readable to 253 s of 336 s, no error, FLAC's exact total.
    {
        const auto said = damagedAudioFrom(numbers(0, 0, 253 * r, 336 * r, true));
        check(said && said->unreadableFromSeconds && std::abs(*said->unreadableFromSeconds - 253.0) < 1e-9
                  && !said->damagedAtSeconds,
              "rule: a decode short of an exact length is said, from where it ended");
    }
    check(!damagedAudioFrom(numbers(0, 0, 253 * r, 336 * r, false)),
          "rule: a decode short of an estimated length alone says nothing");
    {
        const std::uint64_t within = static_cast<std::uint64_t>(gui::DamagedAudioEndedEarlySeconds * 44100.0);
        check(!damagedAudioFrom(numbers(0, 0, 336 * r - within, 336 * r, true)),
              "rule: a decode short by no more than the threshold says nothing");
    }
    {
        const auto said = damagedAudioFrom(numbers(0, 0, 100 * r, 0, false, true));
        check(said && said->unreadableFromSeconds && std::abs(*said->unreadableFromSeconds - 100.0) < 1e-9,
              "rule: a decode stopped on an error is said, from where it stopped");
    }
    {
        const auto said = damagedAudioFrom(numbers(1, 50 * r, 120 * r, 300 * r, true));
        check(said && said->damagedAtSeconds && said->unreadableFromSeconds,
              "rule: both said where both hold");
    }
    // Ended at its damage, against an estimated length (an MP3 without a
    // length header): said only when far short, by seconds and by share.
    {
        const auto said = damagedAudioFrom(numbers(1, 253 * r, 253 * r, 336 * r, false));
        check(said && said->unreadableFromSeconds && std::abs(*said->unreadableFromSeconds - 253.0) < 1e-9
                  && !said->damagedAtSeconds,
              "rule: ended at its damage 83 s short of an estimate: said, from where it ended");
    }
    check(!damagedAudioFrom(numbers(1, 336 * r - 2205, 336 * r - 2205, 336 * r, false)),
          "rule: ended at its damage 0.05 s short of an estimate (a junk tail, a cut last frame): nothing");
    check(!damagedAudioFrom(numbers(1, 588 * r, 588 * r, 600 * r, false)),
          "rule: ended at its damage 12 s short of a 600 s estimate, 2 %: nothing (both margins must hold)");
    {
        // A decoder that gives one more frame it held after the damage
        // (an MP3's 1152 samples) still ended at its damage.
        const auto said = damagedAudioFrom(numbers(1, 253 * r, 253 * r + 1152, 336 * r, false));
        check(said && said->unreadableFromSeconds, "rule: one block after the damage still ended at it");
    }
    check(!damagedAudioFrom(numbers(0, 0, 253 * r, 336 * r, false)),
          "rule: short of an estimate without damage at its end: nothing");
    {
        // Damage at 100 s, 153 s decoded after it, short of an estimate:
        // said as damaged at, not as ended early.
        const auto said = damagedAudioFrom(numbers(1, 100 * r, 253 * r, 336 * r, false));
        check(said && said->damagedAtSeconds && !said->unreadableFromSeconds,
              "rule: not ended at its damage, short of an estimate: damaged at only");
    }
    check(!damagedAudioFrom(numbers(0, 0, 300 * r, 300 * r, true)), "rule: an intact decode says nothing");
    DecodeDamage noRate = numbers(1, 10 * r, 300 * r, 300 * r, true);
    noRate.sampleRate = 0;
    check(!damagedAudioFrom(noRate), "rule: no sample rate, no place to say: nothing");
}

void theWords()
{
    gui::DamagedAudio damaged;
    damaged.damagedAtSeconds = 102.9;
    check(gui::damagedAudioWords(damaged) == "audio damaged at 1:42: the beat grid after it may be off",
          "words: damaged at, cut to the second: " + gui::damagedAudioWords(damaged));
    gui::DamagedAudio ended;
    ended.unreadableFromSeconds = 253.4;
    check(gui::damagedAudioWords(ended) == "audio unreadable from 4:13: analysed up to there",
          "words: unreadable from: " + gui::damagedAudioWords(ended));
    gui::DamagedAudio both;
    both.damagedAtSeconds = 61.0;
    both.unreadableFromSeconds = 3723.0;
    check(gui::damagedAudioWords(both)
              == "audio damaged at 1:01: the beat grid after it may be off; audio unreadable from 1:02:03: "
                 "analysed up to there",
          "words: both, an hour written as h:mm:ss: " + gui::damagedAudioWords(both));
    check(gui::damagedAudioNote(0).empty(), "note: none for no track");
    check(gui::damagedAudioNote(1) == "One track has damaged audio; analysed from the readable part.",
          "note: singular: " + gui::damagedAudioNote(1));
    check(gui::damagedAudioNote(3) == "3 tracks have damaged audio; analysed from the readable part.",
          "note: plural: " + gui::damagedAudioNote(3));
}

struct Made
{
    std::string intact;
    std::string middle;
    std::string cut;
    std::string lastFrame;
    std::string givenUp;
};

bool makeFiles(const std::filesystem::path &dir, Made &made)
{
    std::filesystem::create_directories(dir);
    const std::vector<std::int32_t> kicks = hand_flac::kickTrain(Seconds, 120.0);
    made.intact = pathToUtf8(dir / "intact.flac");
    made.middle = pathToUtf8(dir / "middle.flac");
    made.cut = pathToUtf8(dir / "cut.flac");
    made.lastFrame = pathToUtf8(dir / "last-frame.flac");
    made.givenUp = pathToUtf8(dir / "given-up.flac");
    bool ok = true;
    for (const std::string *path : {&made.intact, &made.middle, &made.cut, &made.lastFrame}) {
        ok = ok && hand_flac::writeHandFlac(*path, 16, 1, kicks);
    }
    const std::size_t frames = (kicks.size() + hand_flac::BlockFrames - 1) / hand_flac::BlockFrames;
    ok = ok && hand_flac::breakFrame(made.middle, MiddleFrame);
    ok = ok && hand_flac::cutBeforeFrame(made.cut, CutFrame);
    ok = ok && hand_flac::breakFrame(made.lastFrame, frames - 1);
    // 72 s, every other frame from GivenUpFrame (20.9 s, well past the
    // floor of clean audio an analysis of it needs) on broken: more broken
    // frames than the decoder takes (gui::ImportAnalysisMostDamagedPackets),
    // so it gives up on them.
    const std::vector<std::int32_t> longer = hand_flac::kickTrain(72.0, 120.0);
    const std::size_t longerFrames = (longer.size() + hand_flac::BlockFrames - 1) / hand_flac::BlockFrames;
    ok = ok && hand_flac::writeHandFlac(made.givenUp, 16, 1, longer)
         && (longerFrames - GivenUpFrame) / 2 > static_cast<std::size_t>(gui::ImportAnalysisMostDamagedPackets)
         && hand_flac::breakFrames(made.givenUp, GivenUpFrame, longerFrames, 2);
    return ok;
}

// Reads `source` to its end, asking decodeDamage() before the last read.
std::optional<DecodeDamage> readThrough(infrastructure::audio::FfmpegPcmSource &source, bool &answeredEarly)
{
    std::vector<float> piece(4096);
    answeredEarly = source.decodeDamage().has_value();
    while (source.read(piece) > 0) {
    }
    return source.decodeDamage();
}

void throughTheDecoder(const Made &made)
{
    const std::uint64_t total = static_cast<std::uint64_t>(Seconds * static_cast<double>(hand_flac::Rate));
    const auto read = [](const std::string &file, const std::string &label) {
        infrastructure::audio::FfmpegPcmSource source(file);
        bool early = true;
        const std::optional<DecodeDamage> met = readThrough(source, early);
        check(!early, label + ": no answer before the last read");
        check(met.has_value(), label + ": an answer after the last read");
        return met;
    };

    if (const auto met = read(made.intact, "intact")) {
        check(met->damagedPackets == 0 && met->decodedFrames == total && met->statedFrames == total && met->statedExact
                  && !met->stoppedOnError,
              "intact: no damage, all " + std::to_string(met->decodedFrames) + " frames, STREAMINFO's total exact");
        check(!gui::damagedAudioFrom(*met), "intact: nothing said");
    }
    if (const auto met = read(made.middle, "middle")) {
        const double at = static_cast<double>(met->firstDamageAtFrame) / met->sampleRate;
        // Where the lost frame was in the decoded audio. With lavc 60 it is
        // one packet at exactly 1000 frames and every later frame decodes;
        // another FFmpeg may join the broken frame to the next, so the place
        // is held to a frame or so and the numbers are printed.
        std::cout << "        middle: " << met->damagedPackets << " packet(s), first at frame "
                  << met->firstDamageAtFrame << " (the broken one starts at " << MiddleFrame * hand_flac::BlockFrames
                  << "), decoded " << met->decodedFrames << " of " << total << "\n";
        check(met->damagedPackets >= 1 && std::abs(at - frameSeconds(MiddleFrame)) < 0.05,
              "middle: damage counted at the broken frame, " + std::to_string(at) + " s");
        check(met->decodedFrames > met->firstDamageAtFrame + 10 * hand_flac::Rate,
              "middle: the audio after it decoded");
        const auto said = gui::damagedAudioFrom(*met);
        check(said && said->damagedAtSeconds && gui::damagedAudioClock(*said->damagedAtSeconds) == "0:23",
              "middle: said, damaged at 0:23");
    }
    if (const auto met = read(made.cut, "cut")) {
        check(met->decodedFrames == CutFrame * hand_flac::BlockFrames && met->statedFrames == total && met->statedExact,
              "cut: decoded " + std::to_string(met->decodedFrames) + " frames of the stated " + std::to_string(total));
        const auto said = gui::damagedAudioFrom(*met);
        check(said && said->unreadableFromSeconds && gui::damagedAudioClock(*said->unreadableFromSeconds) == "0:18"
                  && !said->damagedAtSeconds,
              "cut: said, unreadable from 0:18");
    }
    if (const auto met = read(made.givenUp, "given up")) {
        std::cout << "        given up: " << met->damagedPackets << " damaged packet(s), decoded "
                  << met->decodedFrames << ", stopped on an error " << met->stoppedOnError << "\n";
        // The reader stops on the packet that takes it past its limit, so
        // a give-up always counts the limit plus one: this pins the app's
        // copy of the limit (gui::ImportAnalysisMostDamagedPackets) to the
        // reader's.
        check(met->stoppedOnError && met->damagedPackets == gui::ImportAnalysisMostDamagedPackets + 1,
              "given up: the decoder stopped on the damage, one past the most it takes");
        const auto said = gui::damagedAudioFrom(*met);
        check(said && said->unreadableFromSeconds, "given up: said unreadable from where it stopped");
    }
    if (const auto met = read(made.lastFrame, "last frame")) {
        check(!gui::damagedAudioFrom(*met), "last frame: nothing said, nothing after it is shifted");
    }
}

void throughTheAnalysis(const Made &made)
{
    gui::AnalysisMemoryGate gate([]() { return std::optional<std::uint64_t>(); });
    const auto analyse = [&gate](const std::string &file) {
        return gui::analyseSourceForImport(
            file, [&file]() { return infrastructure::audio::openAnalysisPcmSource(file); },
            application::CancellationToken{}, {}, gate);
    };
    check(infrastructure::audio::ownDecoderInUse(), "analysis: the app's own decoder is the one in use");
    {
        const auto analysis = analyse(made.intact);
        check(analysis && !analysis->beats.empty(), "analysis, intact: a grid");
        check(analysis && !analysis->damagedAudio, "analysis, intact: nothing said");
    }
    {
        const auto analysis = analyse(made.middle);
        check(analysis && !analysis->beats.empty(), "analysis, middle: a grid all the same");
        check(analysis && analysis->damagedAudio && analysis->damagedAudio->damagedAtSeconds
                  && std::abs(*analysis->damagedAudio->damagedAtSeconds - frameSeconds(MiddleFrame)) < 0.05,
              "analysis, middle: carries damaged at its place");
    }
    {
        const auto analysis = analyse(made.cut);
        check(analysis && !analysis->waveform.entries.empty(), "analysis, cut: analysed up to the cut");
        check(analysis && analysis->damagedAudio && analysis->damagedAudio->unreadableFromSeconds
                  && std::abs(*analysis->damagedAudio->unreadableFromSeconds - frameSeconds(CutFrame)) < 1e-6,
              "analysis, cut: carries unreadable from the cut");
    }
    {
        const auto analysis = analyse(made.lastFrame);
        check(analysis && !analysis->beats.empty(), "analysis, last frame: a grid");
        check(analysis && !analysis->damagedAudio, "analysis, last frame: nothing said");
    }
    {
        // The decoder gives up on the damage: what was read is analysed,
        // and said to end where the decode ended.
        const auto analysis = analyse(made.givenUp);
        check(analysis && !analysis->waveform.entries.empty(), "analysis, given up: analysed what was read");
        check(analysis && !analysis->beats.empty(), "analysis, given up: a grid of what was read");
        // Where it ends depends on whether a decoder gives the good frames
        // between the broken ones (lavc 60 gives none, ending at 13.9 s):
        // somewhere from the first broken frame to well before the end.
        check(analysis && analysis->damagedAudio && analysis->damagedAudio->unreadableFromSeconds
                  && *analysis->damagedAudio->unreadableFromSeconds > frameSeconds(GivenUpFrame) - 0.05
                  && *analysis->damagedAudio->unreadableFromSeconds < 60.0,
              "analysis, given up: carries unreadable from where the decode ended: "
                  + (analysis && analysis->damagedAudio ? gui::damagedAudioWords(*analysis->damagedAudio)
                                                        : std::string("nothing said")));
    }
    {
        // A cancel as the same decode ends is a cancel still.
        application::CancellationToken cancel;
        bool cancelled = false;
        try {
            gui::analyseSourceForImport(
                made.givenUp,
                [&made, &cancel]() -> std::unique_ptr<domain::PcmSource> {
                    // Cancels on the read that ends the decode, after the
                    // decoder gave up: the analysis of what was read must
                    // still give way to the cancel.
                    struct Cancelling : domain::PcmSource, infrastructure::audio::DecodeDamageReporting
                    {
                        std::unique_ptr<domain::PcmSource> source;
                        application::CancellationToken &cancel;
                        Cancelling(std::unique_ptr<domain::PcmSource> s, application::CancellationToken &c)
                            : source(std::move(s)), cancel(c)
                        {
                        }
                        int sampleRate() const override { return source->sampleRate(); }
                        std::size_t read(std::span<float> out) override
                        {
                            const std::size_t got = source->read(out);
                            if (got == 0) {
                                cancel.cancel();
                            }
                            return got;
                        }
                        std::string error() const override { return source->error(); }
                        std::optional<DecodeDamage> decodeDamage() const override
                        {
                            return infrastructure::audio::decodeDamageOf(*source);
                        }
                    };
                    return std::make_unique<Cancelling>(infrastructure::audio::openAnalysisPcmSource(made.givenUp),
                                                        cancel);
                },
                cancel, {}, gate);
        } catch (const application::OperationCancelled &) {
            cancelled = true;
        }
        check(cancelled, "analysis, given up: a cancel as the decode ends is still a cancel");
    }
    check(gate.inHand() == 0, "analysis: every ticket back");
}

// MP3s made byte by byte (mp3_fixture.hpp: silent frames of 128 kbps at
// 44.1 kHz, 26 ms each), as no real library showed these: an intact one
// with and without a length header (Xing), one whose last frame is cut,
// one with junk after its last frame, and one whose second half is
// overwritten. Each through the decoder, its counts printed for the
// record, and what the rule says of it.
void mp3s(const std::filesystem::path &dir)
{
    namespace mp3 = test_fixture::mp3;
    constexpr int Frames = 1500;  // 39.2 s
    std::filesystem::create_directories(dir);
    const auto read = [](const std::filesystem::path &file, const std::string &label) {
        infrastructure::audio::FfmpegPcmSource source(pathToUtf8(file));
        bool early = true;
        const std::optional<DecodeDamage> met = readThrough(source, early);
        check(met.has_value(), label + ": an answer");
        if (met) {
            std::cout << "        " << label << ": damaged " << met->damagedPackets << " (first at frame "
                      << met->firstDamageAtFrame << ", last at " << met->lastDamageAtFrame << "), decoded "
                      << met->decodedFrames << ", stated " << met->statedFrames
                      << (met->statedExact ? " exact" : " estimated") << ", stopped on error "
                      << met->stoppedOnError << "\n";
        }
        return met;
    };
    const auto junk = [](std::size_t size) {
        std::vector<unsigned char> bytes(size);
        std::uint32_t x = 0x9E3779B9u;
        for (unsigned char &b : bytes) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            b = static_cast<unsigned char>(x);
        }
        return bytes;
    };
    const auto append = [](const std::filesystem::path &file, const std::vector<unsigned char> &bytes) {
        std::ofstream out(file, std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };

    const std::filesystem::path plain = dir / "plain.mp3";
    mp3::writeMp3(plain, Frames, false);
    if (const auto met = read(plain, "mp3 without a length header")) {
        check(!gui::damagedAudioFrom(*met), "mp3 without a length header: nothing said");
    }
    const std::filesystem::path xing = dir / "xing.mp3";
    mp3::writeMp3(xing, Frames, true);
    if (const auto met = read(xing, "mp3 with a length header")) {
        check(!gui::damagedAudioFrom(*met), "mp3 with a length header: nothing said");
    }
    for (const bool header : {false, true}) {
        const std::string with = header ? " (length header)" : " (no length header)";
        const std::filesystem::path cut = dir / (header ? "cut-last-xing.mp3" : "cut-last.mp3");
        mp3::writeMp3(cut, Frames, header);
        std::filesystem::resize_file(cut, std::filesystem::file_size(cut) - 200);
        if (const auto met = read(cut, "mp3 whose last frame is cut" + with)) {
            check(!gui::damagedAudioFrom(*met), "mp3 whose last frame is cut" + with + ": nothing said");
        }
        const std::filesystem::path tail = dir / (header ? "junk-tail-xing.mp3" : "junk-tail.mp3");
        mp3::writeMp3(tail, Frames, header);
        std::vector<unsigned char> tag(128, 0);
        std::memcpy(tag.data(), "TAG", 3);
        append(tail, junk(4096));
        append(tail, tag);
        if (const auto met = read(tail, "mp3 with a junk tail" + with)) {
            check(!gui::damagedAudioFrom(*met), "mp3 with a junk tail" + with + ": nothing said");
        }
    }
    // The second half overwritten, the file as long as before: its length,
    // estimated from its size, still the whole. The decoder counts the
    // junk as damaged packets, all where the sound ends (53 of them with
    // lavc 60), and nothing decodes after: ended at its damage, half of an
    // estimate short, so said from there.
    const std::filesystem::path half = dir / "half-overwritten.mp3";
    mp3::writeMp3(half, Frames, false);
    {
        const std::uintmax_t size = std::filesystem::file_size(half);
        std::fstream out(half, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(static_cast<std::streamoff>(size / 2));
        const std::vector<unsigned char> bytes = junk(static_cast<std::size_t>(size - size / 2));
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    if (const auto met = read(half, "mp3 whose second half is overwritten")) {
        const auto said = gui::damagedAudioFrom(*met);
        // Unreadable from about where the junk starts (19.6 s); how much
        // of the last good frame a decoder still gives, and whether it
        // finds a frame in the junk, differs between FFmpeg versions.
        const double half = mp3::expectedSeconds(Frames) / 2.0;
        check(said && said->unreadableFromSeconds && std::abs(*said->unreadableFromSeconds - half) < 1.0,
              "mp3 whose second half is overwritten: said unreadable from near the half: "
                  + (said ? gui::damagedAudioWords(*said) : std::string("nothing said")));
    }
}

void unknown()
{
    domain::InMemoryPcmSource memory(std::vector<float>(44100, 0.0f), 44100);
    std::vector<float> piece(4096);
    while (memory.read(piece) > 0) {
    }
    check(!infrastructure::audio::decodeDamageOf(memory), "a source that cannot tell is unknown, not undamaged");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    theRule();
    theWords();
    unknown();
    Made made;
    const std::filesystem::path dir = testing::scratchRoot() / "decode_damage_test";
    // Every part runs whatever an earlier one found, so one failure does
    // not hide another; the FLAC parts need their files.
    const bool madeFiles = makeFiles(dir, made);
    check(madeFiles, "the test made its four FLACs");
    if (madeFiles) {
        throughTheDecoder(made);
        throughTheAnalysis(made);
    }
    mp3s(testing::scratchRoot() / "decode_damage_test_mp3");
    std::cout << (failures == 0 ? "decode_damage_test: all checks passed\n" : "decode_damage_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
