// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/analysis.hpp"

namespace musicanalyze
{

Analyzer::Analyzer(int sampleRateHz, const GridOptions &options, CachePolicy cachePolicy)
    : m_grid(sampleRateHz, options, cachePolicy), m_key(sampleRateHz), m_waveform(sampleRateHz) {}

void Analyzer::feed(std::span<const float> samples)
{
    m_waveform.feed(samples);
    m_grid.feed(samples);
    m_key.feed(samples);
}

Analysis Analyzer::finish()
{
    Analysis analysis;
    analysis.waveform = m_waveform.finish();
    analysis.grid = m_grid.finish();
    analysis.key = m_key.finish();
    analysis.revisions = revisions();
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
    m_grid.cancel();
    m_key.cancel();
    m_waveform.cancel();
}

Analysis analyze(std::span<const float> samples, int sampleRateHz, const GridOptions &options, std::stop_token stop)
{
    Analyzer analyzer(sampleRateHz, options);
    const std::stop_callback cancelOnStop(stop, [&analyzer] { analyzer.cancel(); });
    analyzer.feed(samples);
    return analyzer.finish();
}

}  // namespace musicanalyze
