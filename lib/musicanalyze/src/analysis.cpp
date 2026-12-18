// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/analysis.hpp"

namespace musicanalyze
{

// The three parts. A moved-from Analyzer holds none (its d is null): it is
// spent.
class Analyzer::Private
{
public:
    Private(int sampleRateHz, const GridOptions &options, CachePolicy cachePolicy)
        : grid(sampleRateHz, options, cachePolicy), key(sampleRateHz), waveform(sampleRateHz)
    {
    }
    BeatGridAnalyzer grid;
    KeyAnalyzer key;
    WaveformMeter waveform;
};

Analyzer::Analyzer(int sampleRateHz, const GridOptions &options, CachePolicy cachePolicy)
    : d(std::make_unique<Private>(sampleRateHz, options, cachePolicy))
{
}

Analyzer::~Analyzer() = default;

Analyzer::Analyzer(Analyzer &&) noexcept = default;

Analyzer &Analyzer::operator=(Analyzer &&) noexcept = default;

void Analyzer::feed(std::span<const float> samples)
{
    if (!d) {
        return;
    }
    d->waveform.feed(samples);
    d->grid.feed(samples);
    d->key.feed(samples);
}

Analysis Analyzer::finish()
{
    Analysis analysis;
    analysis.revisions = revisions();
    if (!d) {
        // As its three parts would say, were they moved from.
        analysis.grid.error = AnalysisError::AlreadyFinished;
        analysis.key.error = AnalysisError::AlreadyFinished;
        analysis.waveform.error = AnalysisError::AlreadyFinished;
        return analysis;
    }
    analysis.waveform = d->waveform.finish();
    analysis.grid = d->grid.finish();
    analysis.key = d->key.finish();
    // A cancel that came between the parts' finishing cancels them all:
    // the call answers Cancelled, with no result, and never a part of one.
    if (analysis.waveform.error == AnalysisError::Cancelled || analysis.grid.error == AnalysisError::Cancelled
        || analysis.key.error == AnalysisError::Cancelled) {
        const auto tempoRange = analysis.grid.tempoRange;
        analysis.grid = {};
        analysis.grid.tempoRange = tempoRange;
        analysis.grid.error = AnalysisError::Cancelled;
        analysis.key = {};
        analysis.key.error = AnalysisError::Cancelled;
        analysis.waveform = {};
        analysis.waveform.error = AnalysisError::Cancelled;
    }
    return analysis;
}

void Analyzer::cancel() noexcept
{
    if (!d) {
        return;
    }
    d->grid.cancel();
    d->key.cancel();
    d->waveform.cancel();
}

Analysis analyze(std::span<const float> samples, int sampleRateHz, const GridOptions &options, std::stop_token stop)
{
    Analyzer analyzer(sampleRateHz, options);
    const std::stop_callback cancelOnStop(stop, [&analyzer] { analyzer.cancel(); });
    analyzer.feed(samples);
    return analyzer.finish();
}

}  // namespace musicanalyze
