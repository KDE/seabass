// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "domain/grid_analyser.hpp"
#include "musicanalyze/grid.hpp"

namespace seabass::domain
{

// The tempos an analysis may give out, and those with the grid's shape
// (musicanalyze::GridShape, not to be mixed up with domain::GridShape, a
// grid's tempo and first beat) as the analysis takes them;
// musicanalyze/grid.hpp says what a range means and how one is made valid.
using musicanalyze::GridOptions;
using musicanalyze::TempoRange;

// The grid's shape from Seabass's two choices (Preferences, the tools):
// a whole BPM preferred where one fits, and only straight grids.
constexpr musicanalyze::GridShape gridShapeOf(bool preferWholeBpm, bool straightOnly)
{
    if (preferWholeBpm) {
        return straightOnly ? musicanalyze::GridShape::StraightWholeBpm : musicanalyze::GridShape::PreferWholeBpm;
    }
    return straightOnly ? musicanalyze::GridShape::StraightOnly : musicanalyze::GridShape::FollowTempo;
}

// The two choices back from a shape.
constexpr bool prefersWholeBpm(musicanalyze::GridShape shape)
{
    return shape == musicanalyze::GridShape::PreferWholeBpm || shape == musicanalyze::GridShape::StraightWholeBpm;
}

constexpr bool isStraightOnly(musicanalyze::GridShape shape)
{
    return shape == musicanalyze::GridShape::StraightOnly || shape == musicanalyze::GridShape::StraightWholeBpm;
}

// Seabass's own beat grid analyser behind the GridAnalyser port, for the
// benchmark and the tests, which run every analyser through that port.
// The analysis itself is the library's (lib/musicanalyze, grid.hpp, where
// what it does is written down); this reads a source to its end and
// hands it over piece by piece, so the track is never held.
class SeabassGridAnalyser : public GridAnalyser
{
public:
    explicit SeabassGridAnalyser(const GridOptions &options = {})
        : m_options{musicanalyze::usableTempoRange(options.tempoRange), options.shape}
    {
    }

    std::string name() const override { return "seabass"; }

    GridAnalysis analyse(PcmSource &source) override
    {
        musicanalyze::BeatGridAnalyzer analyser(source.sampleRate(), m_options);
        std::vector<float> piece(65536);
        for (;;) {
            const std::size_t got = source.read(piece);
            if (got == 0) {
                break;
            }
            analyser.feed(std::span<const float>(piece.data(), got));
        }
        if (!source.error().empty()) {
            GridAnalysis failed;
            failed.failure = source.error();
            return failed;
        }
        return GridAnalysis(analyser.finish());
    }

    // The same analysis of samples the caller holds already (mono, on the
    // timeline the beats come back on). No samples, or no sample rate:
    // the error says so.
    musicanalyze::GridAnalysis analyseSamples(std::span<const float> samples, int sampleRateHz) const
    {
        return musicanalyze::gridFromSamples(samples, sampleRateHz, m_options);
    }

    // The range in use: the one given, made valid.
    TempoRange tempoRange() const { return m_options.tempoRange; }
    // The options in use: the range made valid, and the shape asked for.
    GridOptions options() const { return m_options; }

private:
    GridOptions m_options;
};

}  // namespace seabass::domain
