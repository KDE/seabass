// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "track_import_analysis.hpp"

#include <QThread>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <string>

#include "analysis_resources.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "domain/audio_analysis.hpp"
#include "domain/pcm_source.hpp"
#include "gui/edit/damaged_audio.hpp"

#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "musicanalyze/version.hpp"


namespace seabass::gui
{

int importAnalysisJobs()
{
    return analysisJobsFor(cpuCores(), QThread::idealThreadCount());
}

std::shared_ptr<const ImportAnalysis> analyseSourceForImport(
    const std::string &audioFile, const std::function<std::unique_ptr<domain::PcmSource>()> &open,
    const application::CancellationToken &cancel, const domain::GridOptions &options, AnalysisMemoryGate &gate,
    double maxSeconds, std::string *whyNot)
{
    const auto refused = [whyNot](const char *why) -> std::shared_ptr<const ImportAnalysis> {
        if (whyNot != nullptr) {
            *whyNot = why;
        }
        return nullptr;
    };
    if (whyNot != nullptr) {
        whyNot->clear();
    }
    cancel.throwIfCancelled();
    markAnalysisThread();
    // Asked before every file: whether the computer has the memory for
    // one more now. Given back when this call ends, however it ends.
    struct Turn
    {
        AnalysisMemoryGate &gate;
        int ticket;
        ~Turn() { gate.leave(ticket); }
    };
    const Turn turn{gate, gate.enter(cancel)};
    // The file as it was before the decoder opened it: an analysis gets
    // a provenance only when it is the same after the last sample.
    const auto measure = [&audioFile]() -> std::optional<std::pair<std::uint64_t, std::int64_t>> {
        std::error_code ec;
        const std::filesystem::path path = pathFromUtf8(audioFile);
        const std::uintmax_t size = std::filesystem::file_size(path, ec);
        if (ec) {
            return std::nullopt;
        }
        const auto written = seabass::infrastructure::lastWriteTime(path, ec);
        if (ec) {
            return std::nullopt;
        }
        return std::make_pair(static_cast<std::uint64_t>(size), infrastructure::stick_backup::toUnixSeconds(written));
    };
    const auto before = measure();
    const std::unique_ptr<domain::PcmSource> decoder = open();
    if (!decoder || decoder->sampleRate() <= 0) {
        return refused(NotAnalysedWhy::AudioNotRead);
    }
    // The decoder as the analyser reads it: a cancel is asked at every
    // piece, the gate is told how far this file has got (and may hold it
    // there while memory is short), and a file that goes on past
    // `maxSeconds` is ended there and given up.
    class Watched : public domain::PcmSource
    {
    public:
        Watched(domain::PcmSource &source, const application::CancellationToken &cancel, AnalysisMemoryGate &gate,
                int ticket, double maxSeconds)
            : m_source(source), m_cancel(cancel), m_gate(gate), m_ticket(ticket), m_maxSeconds(maxSeconds)
        {
        }
        int sampleRate() const override { return m_source.sampleRate(); }
        std::size_t read(std::span<float> out) override
        {
            m_cancel.throwIfCancelled();
            if (m_tooLong) {
                return 0;
            }
            const std::size_t got = m_source.read(out);
            m_read += got;
            const double seconds = static_cast<double>(m_read) / m_source.sampleRate();
            if (seconds > m_maxSeconds) {
                m_tooLong = true;
                return 0;
            }
            m_gate.noteRead(m_ticket, seconds, m_source.sampleRate(), m_cancel);
            return got;
        }
        std::string error() const override { return m_source.error(); }
        std::size_t samplesRead() const { return m_read; }
        bool tooLong() const { return m_tooLong; }

    private:
        domain::PcmSource &m_source;
        const application::CancellationToken &m_cancel;
        AnalysisMemoryGate &m_gate;
        int m_ticket;
        double m_maxSeconds;
        std::size_t m_read = 0;
        bool m_tooLong = false;
    };
    Watched watched(*decoder, cancel, gate, turn.ticket, maxSeconds);
    std::string decodeError;
    domain::AudioAnalysis made = domain::analyseAudio(watched, options, &decodeError);
    // What the decode met, once its last sample is read. The decoder
    // itself, not the watch around it, knows; one that cannot tell (Qt
    // Multimedia's) says nothing.
    const std::optional<infrastructure::audio::DecodeDamage> damage = infrastructure::audio::decodeDamageOf(*decoder);
    // A decode that ended on an error is analysed from what was read only
    // where the error was the audio's own damage and enough was read: the
    // person asked for an analysis made as best it can be, and is told
    // where it stops. The app's decoder counts every packet or frame its
    // codec refuses as damage and goes on, and ends with an error only past
    // ImportAnalysisMostDamagedPackets of them; so more damage than that,
    // with an error, is that stop and nothing else. Every other error is
    // refused as before, since what was read says nothing about the audio:
    // a stall or a read that failed (a stick that stopped answering, the
    // file gone), a file that could not be opened, a decoder out of memory.
    // A cancel never gets here (it throws), and a file past a day of audio
    // is broken.
    // The floor is on the clean audio before the first damage, not on all
    // that was read: a file damaged from its first seconds on is gapped
    // audio throughout, however much of it came through.
    const bool stoppedOnDamage = !decodeError.empty() && damage && damage->stoppedOnError
                                 && damage->damagedPackets > ImportAnalysisMostDamagedPackets && damage->sampleRate > 0
                                 && static_cast<double>(damage->firstDamageAtFrame) / damage->sampleRate
                                        >= ImportAnalysisShortestReadSeconds;
    if (!decodeError.empty() && !stoppedOnDamage) {
        // A decoder that gave up on its damage, with too little clean
        // audio before it.
        if (damage && damage->stoppedOnError && damage->damagedPackets > ImportAnalysisMostDamagedPackets) {
            return refused(NotAnalysedWhy::DamagedFromStart);
        }
        // Both decoders end a decode that stopped giving audio with an
        // error that says "gave nothing for" its wait
        // (QtMultimediaPcmSource, FfmpegPcmSource).
        if (decodeError.find("gave nothing for") != std::string::npos) {
            return refused(NotAnalysedWhy::Stalled);
        }
        return refused(NotAnalysedWhy::ReadNotFinished);
    }
    if (watched.tooLong()) {
        return refused(NotAnalysedWhy::Endless);
    }
    if (watched.samplesRead() == 0) {
        return refused(NotAnalysedWhy::NoAudio);
    }
    cancel.throwIfCancelled();
    auto analysis = std::make_shared<ImportAnalysis>();
    analysis->waveform = std::move(made.waveform);
    if (made.grid.isValid() && made.grid.usualBpm > 0.0) {
        analysis->beats = std::move(made.grid.beats);
        analysis->bpm = made.grid.usualBpm;
        analysis->confidence = made.grid.confidence;
        analysis->followsTempo = made.grid.shape == musicanalyze::GridShape::FollowTempo;
    }
    if (made.key.key) {
        analysis->key = domain::keyName(*made.key.key);
        analysis->keyMargin = made.key.margin;
    }
    // A damaged file is analysed from its readable part, and the person is
    // told (damaged_audio.hpp). Kept with the analysis in the stick's
    // ledger too, for the track's details: "?" where the decoder cannot
    // tell.
    std::string damagedAudioField = "?";
    if (damage) {
        analysis->damagedAudio = damagedAudioFrom(*damage);
        damagedAudioField = damagedAudioLedgerField(analysis->damagedAudio);
    }
    if (const auto after = measure(); before && after == before) {
        const domain::TempoRange used = made.grid.tempoRange;
        ImportAnalysis::Provenance provenance;
        provenance.inputRevision = infrastructure::audio::AnalysisInputRevision;
        provenance.gridRevision = made.revisions.grid;
        provenance.keyRevision = made.revisions.key;
        provenance.waveformRevision = made.revisions.waveform;
        provenance.libraryVersion = musicanalyze::version();
        provenance.tempoMin = infrastructure::local::formatTempoBpm(used.lowestBpm);
        provenance.tempoMax = infrastructure::local::formatTempoBpm(used.highestBpm);
        provenance.fileSize = before->first;
        provenance.fileMtimeUnix = before->second;
        if (!analysis->beats.empty()) {
            provenance.gridConfidence = infrastructure::local::formatGridConfidence(analysis->confidence);
            provenance.gridFollowsTempo = analysis->followsTempo ? "1" : "0";
            if (provenance.gridConfidence.empty()) {
                // A confidence out of its range is no confidence: neither
                // is recorded.
                provenance.gridFollowsTempo.clear();
            }
        }
        if (!analysis->key.empty()) {
            provenance.keyMargin = infrastructure::local::formatKeyMargin(analysis->keyMargin);
        }
        provenance.damagedAudio = damagedAudioField;
        provenance.analyserSettings =
            infrastructure::local::formatAnalyserSettings(domain::prefersWholeBpm(options.shape),
                                                         domain::isStraightOnly(options.shape));
        analysis->provenance = std::move(provenance);
    }
    return analysis;
}

std::shared_ptr<const ImportAnalysis> analyseForImport(const std::string &audioFile,
                                                       const application::CancellationToken &cancel,
                                                       const domain::GridOptions &options, std::string *whyNot)
{
#ifdef SEABASS_HAVE_QT_AUDIO
    return analyseSourceForImport(
        audioFile,
        [&audioFile]() -> std::unique_ptr<domain::PcmSource> {
            return infrastructure::audio::openAnalysisPcmSource(audioFile);
        },
        cancel, options, AnalysisMemoryGate::shared(), ImportAnalysisMaxSeconds, whyNot);
#else
    (void)audioFile;
    (void)cancel;
    (void)options;
    if (whyNot != nullptr) {
        *whyNot = NotAnalysedWhy::NoDecoder;
    }
    return nullptr;
#endif
}

}  // namespace seabass::gui
