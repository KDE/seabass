// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/analysis.hpp"

namespace musicanalyze
{

Analyzer::Analyzer(int sampleRateHz, TempoRange range) : m_grid(sampleRateHz, range), m_key(sampleRateHz), m_waveform(sampleRateHz) {}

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
    analysis.bpm = usualBpm(analysis.grid.beats);
    analysis.key = m_key.finish();
    analysis.revisions = revisions();
    return analysis;
}

Analysis analyze(std::span<const float> samples, int sampleRateHz, TempoRange range)
{
    Analyzer analyzer(sampleRateHz, range);
    analyzer.feed(samples);
    return analyzer.finish();
}

}  // namespace musicanalyze
