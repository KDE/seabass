// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The import's analysis of one file (analyseSourceForImport), fed by
// synthetic sources in place of the decoder and with a gate of its own:
//
// 1. A whole source gives an analysis, and the gate's ticket comes back.
// 2. A cancel in the middle of the reading: OperationCancelled, and the
//    ticket comes back.
// 3. A decode error part of the way: no analysis, the ticket back.
// 4. A source that goes on past the longest a file may be: no analysis,
//    the reading stopped there, the ticket back.
// 5. A source that says its decode met damage: the analysis is made all
//    the same and carries what is said (ImportAnalysis::damagedAudio); one
//    that cannot tell (case 1's) carries nothing.
// 6. A decoder that gave up on its damage: analysed from 17.8 s of clean
//    audio, refused from 4.5 s or from 17.8 s damaged from 1 s on, and the
//    same error with less damage refused.
// 7. Why a file has no analysis, in the words the import's result names
//    it with: a decoder that gives nothing (stopped answering), one that
//    cannot be opened, a source with no audio in it, a decode error part
//    of the way, a file past the longest one may be, damage from the
//    first seconds.
// 8. A whole BPM preferred, on a drummer steady at 126 BPM whose hits
//    scatter 12 ms around the beat: the library answers
//    GridShape::StraightWholeBpm (followed without the preference), and
//    the analysis and its ledger fields say the grid does not follow the
//    tempo.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "domain/pcm_source.hpp"
#include "gui/analysis_resources.hpp"
#include "gui/track_import_analysis.hpp"
#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "musicanalyze/grid.hpp"
#include "scratch_path.hpp"
#include "synth_track/synth_track.hpp"

using namespace seabass;
using namespace seabass::gui;

namespace
{

constexpr int Rate = 44100;

// A 220 Hz tone, `seconds` long. After `reads` reads
// it does what `then` says.
class ToneSource : public domain::PcmSource
{
public:
    enum class Then { Nothing, Cancel, Fail };
    ToneSource(double seconds, int reads, Then then, application::CancellationToken *cancel = nullptr)
        : m_total(static_cast<std::size_t>(seconds * Rate)), m_reads(reads), m_then(then),
          m_cancel(cancel)
    {
    }
    int sampleRate() const override { return Rate; }
    std::size_t read(std::span<float> out) override
    {
        ++asked;
        if (!m_error.empty()) {
            return 0;
        }
        if (asked > m_reads) {
            if (m_then == Then::Cancel) {
                m_cancel->cancel();
            } else if (m_then == Then::Fail) {
                m_error = "the stream broke off";
                return 0;
            }
        }
        const std::size_t count = std::min(out.size(), m_total - m_position);
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 220.0 * static_cast<double>(m_position + i) / Rate));
        }
        m_position += count;
        samplesGiven = m_position;
        return count;
    }
    std::string error() const override { return m_error; }

    int asked = 0;
    std::size_t samplesGiven = 0;

private:
    std::size_t m_total;
    std::size_t m_position = 0;
    int m_reads;
    Then m_then;
    application::CancellationToken *m_cancel;
    std::string m_error;
};

}  // namespace

int main()
{
    AnalysisMemoryGate gate([]() { return std::optional<std::uint64_t>(); });
    const std::string noFile = "/nonexistent/seabass-track-import-analysis-test.wav";
    const auto run = [&](ToneSource *source, const application::CancellationToken &cancel, double maxSeconds,
                         std::string *whyNot = nullptr) {
        return analyseSourceForImport(
            noFile,
            [source]() {
                // Handed out once; the test keeps its own pointer to it.
                struct Borrowed : domain::PcmSource
                {
                    ToneSource *source;
                    explicit Borrowed(ToneSource *s) : source(s) {}
                    int sampleRate() const override { return source->sampleRate(); }
                    std::size_t read(std::span<float> out) override { return source->read(out); }
                    std::string error() const override { return source->error(); }
                };
                return std::unique_ptr<domain::PcmSource>(std::make_unique<Borrowed>(source));
            },
            cancel, {}, gate, maxSeconds, whyNot);
    };

    {
        ToneSource whole(20.0, 0, ToneSource::Then::Nothing);
        const application::CancellationToken cancel;
        std::string whyNot = "unset";
        const auto analysis = run(&whole, cancel, ImportAnalysisMaxSeconds, &whyNot);
        assert(analysis && !analysis->waveform.entries.empty());
        assert(whyNot.empty() && "an analysis made leaves no reason");
        assert(whole.samplesGiven == static_cast<std::size_t>(20.0 * Rate));
        // No file to measure: no provenance.
        assert(!analysis->provenance);
        // A source that cannot tell what its decode met: nothing said.
        assert(!analysis->damagedAudio);
        assert(gate.inHand() == 0);
        std::cout << "case 1 (a whole source: an analysis, the ticket back) OK\n";
    }
    {
        application::CancellationToken cancel;
        ToneSource cut(20.0, 3, ToneSource::Then::Cancel, &cancel);
        bool cancelled = false;
        try {
            run(&cut, cancel, ImportAnalysisMaxSeconds);
        } catch (const application::OperationCancelled &) {
            cancelled = true;
        }
        assert(cancelled && cut.asked >= 4 && cut.asked <= 5);
        assert(gate.inHand() == 0 && "the gate's ticket comes back after a cancel in the middle of a read");
        std::cout << "case 2 (a cancel in the middle of the reading: the ticket back) OK\n";
    }
    {
        ToneSource broken(20.0, 3, ToneSource::Then::Fail);
        const application::CancellationToken cancel;
        std::string whyNot;
        assert(!run(&broken, cancel, ImportAnalysisMaxSeconds, &whyNot) && "a file cut short by a decode error has no analysis");
        assert(whyNot == NotAnalysedWhy::ReadNotFinished);
        assert(broken.samplesGiven > 0);
        assert(gate.inHand() == 0);
        std::cout << "case 3 (a decode error part of the way: no analysis) OK\n";
    }
    {
        // A minute of audio stands in for one that never ends, given up
        // at ten seconds.
        ToneSource endless(60.0, 0, ToneSource::Then::Nothing);
        const application::CancellationToken cancel;
        std::string whyNot;
        assert(!run(&endless, cancel, 10.0, &whyNot) && "a file past the longest a file may be has no analysis");
        assert(whyNot == NotAnalysedWhy::Endless);
        assert(endless.samplesGiven < static_cast<std::size_t>(60 * Rate) && "the reading stopped there");
        // Stopped at the first piece past ten seconds.
        assert(endless.samplesGiven > static_cast<std::size_t>(10 * Rate)
               && endless.samplesGiven < static_cast<std::size_t>(12 * Rate));
        assert(gate.inHand() == 0);
        assert(ImportAnalysisMaxSeconds == 24.0 * 3600.0);
        std::cout << "case 4 (a source past the longest a file may be: given up) OK\n";
    }
    {
        // Twenty seconds whose decoder left a packet out at 10 s: said, with
        // the place, and the analysis made as from any source.
        ToneSource whole(20.0, 0, ToneSource::Then::Nothing);
        infrastructure::audio::DecodeDamage met;
        met.sampleRate = Rate;
        met.damagedPackets = 1;
        met.firstDamageAtFrame = met.lastDamageAtFrame = 10 * Rate;
        met.decodedFrames = 20 * Rate;
        met.statedFrames = 20 * Rate;
        met.statedExact = true;
        const application::CancellationToken cancel;
        const auto analysis = analyseSourceForImport(
            noFile,
            [&whole, met]() {
                struct Reporting : domain::PcmSource, infrastructure::audio::DecodeDamageReporting
                {
                    ToneSource *source;
                    infrastructure::audio::DecodeDamage met;
                    Reporting(ToneSource *s, infrastructure::audio::DecodeDamage m) : source(s), met(m) {}
                    int sampleRate() const override { return source->sampleRate(); }
                    std::size_t read(std::span<float> out) override { return source->read(out); }
                    std::string error() const override { return source->error(); }
                    std::optional<infrastructure::audio::DecodeDamage> decodeDamage() const override { return met; }
                };
                return std::unique_ptr<domain::PcmSource>(std::make_unique<Reporting>(&whole, met));
            },
            cancel, {}, gate, ImportAnalysisMaxSeconds);
        assert(analysis && !analysis->waveform.entries.empty() && "a damaged file is analysed all the same");
        assert(analysis->damagedAudio && analysis->damagedAudio->damagedAtSeconds);
        assert(std::abs(*analysis->damagedAudio->damagedAtSeconds - 10.0) < 1e-9);
        assert(!analysis->damagedAudio->unreadableFromSeconds);
        assert(gate.inHand() == 0);
        std::cout << "case 5 (a source that met damage: analysed, and the damage carried with the place) OK\n";
    }
    {
        // A decoder that gave up on its damage (an error, past the most
        // damaged packets it takes): analysed from what was read where
        // that is enough, refused where it is not; the same error without
        // that much damage is refused as any other.
        // `damagedFrom`: where the first damage was, in seconds; below 0,
        // where the read stopped (clean audio up to there).
        const auto stopped = [&](double seconds, int reads, int damagedPackets, double damagedFrom = -1.0,
                                 std::string *whyNot = nullptr) {
            ToneSource source(seconds, reads, ToneSource::Then::Fail);
            const application::CancellationToken cancel;
            return analyseSourceForImport(
                noFile,
                [&source, damagedPackets, damagedFrom]() {
                    struct GaveUp : domain::PcmSource, infrastructure::audio::DecodeDamageReporting
                    {
                        ToneSource *source;
                        int packets;
                        double from;
                        GaveUp(ToneSource *s, int p, double f) : source(s), packets(p), from(f) {}
                        int sampleRate() const override { return source->sampleRate(); }
                        std::size_t read(std::span<float> out) override { return source->read(out); }
                        std::string error() const override { return source->error(); }
                        std::optional<infrastructure::audio::DecodeDamage> decodeDamage() const override
                        {
                            infrastructure::audio::DecodeDamage met;
                            met.sampleRate = Rate;
                            met.damagedPackets = packets;
                            met.firstDamageAtFrame = from < 0.0 ? source->samplesGiven : static_cast<std::uint64_t>(from * Rate);
                            met.lastDamageAtFrame = source->samplesGiven;
                            met.decodedFrames = source->samplesGiven;
                            met.stoppedOnError = true;
                            return met;
                        }
                    };
                    return std::unique_ptr<domain::PcmSource>(std::make_unique<GaveUp>(&source, damagedPackets, damagedFrom));
                },
                cancel, {}, gate, ImportAnalysisMaxSeconds, whyNot);
        };
        // Twelve pieces of 65,536 samples: 17.8 s read.
        const auto enough = stopped(60.0, 12, ImportAnalysisMostDamagedPackets + 1);
        assert(enough && enough->damagedAudio && enough->damagedAudio->unreadableFromSeconds
               && "a decode given up on its damage after enough audio is analysed, and said");
        // Three pieces: 4.5 s, under ImportAnalysisShortestReadSeconds.
        assert(!stopped(60.0, 3, ImportAnalysisMostDamagedPackets + 1) && "too little read: refused");
        assert(!stopped(60.0, 12, ImportAnalysisMostDamagedPackets) && "an error that is not that stop: refused");
        // 17.8 s read, but damaged from 1 s on: gapped audio throughout.
        std::string whyNot;
        assert(!stopped(60.0, 12, ImportAnalysisMostDamagedPackets + 1, 1.0, &whyNot)
               && "damaged from its first seconds: refused, however much was read");
        assert(whyNot == NotAnalysedWhy::DamagedFromStart);
        assert(!stopped(60.0, 3, ImportAnalysisMostDamagedPackets + 1, -1.0, &whyNot));
        assert(whyNot == NotAnalysedWhy::DamagedFromStart && "too little clean audio before the damage: damaged");
        assert(!stopped(60.0, 12, ImportAnalysisMostDamagedPackets, -1.0, &whyNot));
        assert(whyNot == NotAnalysedWhy::ReadNotFinished && "an error that is not the damage's stop: not read to its end");
        assert(gate.inHand() == 0);
        std::cout << "case 6 (a decode given up on its damage: analysed from enough audio, refused from too little, "
                     "and any other error refused) OK\n";
    }
    {
        // The decoder gives nothing: no sample and, after its wait, the
        // error a stalled decode ends with (QtMultimediaPcmSource's).
        struct GivesNothing : domain::PcmSource
        {
            int sampleRate() const override { return Rate; }
            std::size_t read(std::span<float>) override
            {
                m_error = "the decoder gave nothing for 10000 ms";
                return 0;
            }
            std::string error() const override { return m_error; }
            std::string m_error;
        };
        const application::CancellationToken cancel;
        std::string whyNot;
        const auto nothing = analyseSourceForImport(
            noFile, []() { return std::unique_ptr<domain::PcmSource>(std::make_unique<GivesNothing>()); }, cancel, {},
            gate, ImportAnalysisMaxSeconds, &whyNot);
        assert(!nothing && whyNot == NotAnalysedWhy::Stalled);
        assert(std::string(NotAnalysedWhy::Stalled) == "the audio stopped coming while it was read");

        // The same from FfmpegPcmSource, which says it of the file.
        struct FileGivesNothing : GivesNothing
        {
            std::size_t read(std::span<float>) override
            {
                m_error = "reading the file gave nothing for 10000 ms";
                return 0;
            }
        };
        assert(!analyseSourceForImport(
                   noFile, []() { return std::unique_ptr<domain::PcmSource>(std::make_unique<FileGivesNothing>()); },
                   cancel, {}, gate, ImportAnalysisMaxSeconds, &whyNot)
               && whyNot == NotAnalysedWhy::Stalled);

        // No sample and no error: a file with no audio in it.
        struct Empty : domain::PcmSource
        {
            int sampleRate() const override { return Rate; }
            std::size_t read(std::span<float>) override { return 0; }
            std::string error() const override { return {}; }
        };
        assert(!analyseSourceForImport(
                   noFile, []() { return std::unique_ptr<domain::PcmSource>(std::make_unique<Empty>()); }, cancel, {},
                   gate, ImportAnalysisMaxSeconds, &whyNot)
               && whyNot == NotAnalysedWhy::NoAudio);

        // A decoder that cannot be opened, or opens with no sample rate.
        assert(!analyseSourceForImport(
                   noFile, []() { return std::unique_ptr<domain::PcmSource>(); }, cancel, {}, gate,
                   ImportAnalysisMaxSeconds, &whyNot)
               && whyNot == NotAnalysedWhy::AudioNotRead);
        struct NoRate : Empty
        {
            int sampleRate() const override { return 0; }
        };
        assert(!analyseSourceForImport(
                   noFile, []() { return std::unique_ptr<domain::PcmSource>(std::make_unique<NoRate>()); }, cancel, {},
                   gate, ImportAnalysisMaxSeconds, &whyNot)
               && whyNot == NotAnalysedWhy::AudioNotRead);
        assert(gate.inHand() == 0);
        // A reason Seabass does not know is no reason a second try cannot
        // help: offered again, said as unknown.
        assert(std::string(NotAnalysedWhy::NotAnalysed)
               == "the audio could not be analysed, for a reason Seabass does not know");
        assert(NotAnalysedWhy::againMayHelp(NotAnalysedWhy::NotAnalysed)
               && NotAnalysedWhy::againCannotHelp(NotAnalysedWhy::NotAnalysed).empty());
        std::cout << "case 7 (why a file has no analysis: the decoder gave nothing, could not be opened, no audio, "
                     "a decode error, too long, damaged from the start) OK\n";
    }
    {
        // Steady at 126 BPM, the hits scattered 12 ms around the beat: the
        // library follows that grid unless a whole BPM is preferred, and
        // with the preference keeps it straight at 126, StraightWholeBpm.
        // The other shape that is not FollowTempo, StraightOnly, is what
        // every steady click above gives.
        synth::SynthTrackSpec spec = *synth::synthPreset("house-124");
        spec.tempo.segments = {{1000, 126.0, 126.0}};
        spec.jitterMs = 12.0;
        const synth::SynthTrack track = synth::renderSynthTrack(spec);
        const musicanalyze::GridOptions preferWhole{.shape = musicanalyze::GridShape::PreferWholeBpm};
        assert(musicanalyze::analyzeBeatGrid(track.samples, track.sampleRate).shape == musicanalyze::GridShape::FollowTempo
               && "without the preference the grid follows the scatter");
        assert(musicanalyze::analyzeBeatGrid(track.samples, track.sampleRate, preferWhole).shape
                   == musicanalyze::GridShape::StraightWholeBpm
               && "with it, straight at the whole BPM: the shape this case is about");
        // A file that is there, so the analysis is measured and gets its
        // ledger fields; the audio comes from memory, as above.
        const auto file = testing::scratchRoot() / "track-import-analysis" / "steady 126.wav";
        std::filesystem::create_directories(file.parent_path());
        std::string writeError;
        assert(synth::writeWav16(pathToUtf8(file), track.samples, track.sampleRate, &writeError));
        const application::CancellationToken cancel;
        std::string whyNot;
        const auto analysis = analyseSourceForImport(
            pathToUtf8(file),
            [&track]() {
                return std::unique_ptr<domain::PcmSource>(std::make_unique<domain::InMemoryPcmSource>(track.samples, track.sampleRate));
            },
            cancel, preferWhole, gate, ImportAnalysisMaxSeconds, &whyNot);
        assert(analysis && whyNot.empty() && !analysis->beats.empty());
        assert(std::abs(analysis->bpm - 126.0) < 0.001);
        assert(!analysis->followsTempo && "a straight grid at the whole BPM does not follow the tempo");
        assert(analysis->provenance && analysis->provenance->gridFollowsTempo == "0"
               && "and the ledger says so");
        assert(analysis->provenance->analyserSettings == "w" && "analysed with the whole BPM preferred");
        assert(gate.inHand() == 0);
        std::cout << "case 8 (a whole BPM preferred: a straight grid at 126 BPM, StraightWholeBpm, does not follow the "
                     "tempo, in the analysis and in its ledger fields) OK\n";
    }
    std::cout << "track_import_analysis_test: all cases passed\n";
    return 0;
}
