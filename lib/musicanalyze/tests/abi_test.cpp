// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// The binary compatibility rules that the compiler can check
// (docs/binary-compatibility.md): Analyzer is one pointer to its private
// part, so whatever it holds can change without its size changing; it and
// the other analyzers are move-only with moves that cannot throw, and a
// moved-from one is spent, as its documentation says. Most of it fails to
// compile when a rule is broken.

#include <cstdio>
#include <type_traits>
#include <utility>
#include <vector>

#include "musicanalyze/analysis.hpp"
#include "musicanalyze/experimental/mix.hpp"

using namespace musicanalyze;
using experimental::MixMeter;

namespace
{

// Move-only, with a move that cannot throw.
template<typename T>
constexpr bool isMoveOnly()
{
    return !std::is_copy_constructible_v<T> && !std::is_copy_assignable_v<T> && std::is_nothrow_move_constructible_v<T>
           && std::is_nothrow_move_assignable_v<T>;
}

// One pointer and nothing else, and move-only.
template<typename T>
constexpr bool isOnePointer()
{
    return sizeof(T) == sizeof(void *) && alignof(T) == alignof(void *) && isMoveOnly<T>();
}

static_assert(isOnePointer<Analyzer>(), "Analyzer is one pointer to its private part, move-only");
static_assert(isMoveOnly<BeatGridAnalyzer>(), "BeatGridAnalyzer is move-only");
static_assert(isMoveOnly<KeyAnalyzer>(), "KeyAnalyzer is move-only");
static_assert(isMoveOnly<WaveformMeter>(), "WaveformMeter is move-only");
static_assert(isMoveOnly<MixMeter>(), "MixMeter is move-only");

// The plain enums keep the size they always had (int: the default of an
// enum class, now written out), so no struct that holds one moves.
static_assert(std::is_same_v<std::underlying_type_t<AnalysisError>, int>);
static_assert(std::is_same_v<std::underlying_type_t<CachePolicy>, int>);
static_assert(std::is_same_v<std::underlying_type_t<GridShape>, int>);
static_assert(std::is_same_v<std::underlying_type_t<PitchClass>, int>);
static_assert(std::is_same_v<std::underlying_type_t<Mode>, int>);

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

// Twenty seconds of a click every half second at 44.1 kHz: enough for
// every part to have a result.
std::vector<float> clicks()
{
    constexpr int rate = 44100;
    std::vector<float> samples(std::size_t{rate} * 20, 0.0f);
    for (std::size_t at = 0; at + 64 < samples.size(); at += rate / 2) {
        for (std::size_t i = 0; i < 64; ++i) {
            samples[at + i] = (i % 2 == 0 ? 0.8f : -0.8f);
        }
    }
    return samples;
}

// A moved-from instance: spent, and safe to feed, cancel and finish.
void movedFromIsSpent(const std::vector<float> &samples)
{
    {
        Analyzer to(44100);
        Analyzer from(44100);
        to = std::move(from);
        from.feed(samples);
        from.cancel();
        const Analysis spent = from.finish();
        check(spent.grid.error == AnalysisError::AlreadyFinished && spent.key.error == AnalysisError::AlreadyFinished
                  && spent.waveform.error == AnalysisError::AlreadyFinished,
              "a moved-from Analyzer gives AlreadyFinished in every part");
        check(spent.revisions == revisions(), "a moved-from Analyzer still says the revisions");
        check(spent.grid.tempoRange == TempoRange{}, "a moved-from Analyzer gives the default tempo range");
        to.feed(samples);
        const Analysis found = to.finish();
        check(found.grid.isValid() && found.key.isValid() && found.waveform.isValid() && !found.grid.beats.empty(),
              "the Analyzer moved to analyzes");
    }
    {
        BeatGridAnalyzer from(44100);
        BeatGridAnalyzer to(std::move(from));
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "a moved-from BeatGridAnalyzer is spent");
        to.feed(samples);
        check(to.finish().isValid(), "the BeatGridAnalyzer moved to analyzes");
    }
    {
        KeyAnalyzer from(44100);
        KeyAnalyzer to(std::move(from));
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "a moved-from KeyAnalyzer is spent");
        to.feed(samples);
        check(to.finish().isValid(), "the KeyAnalyzer moved to analyzes");
    }
    {
        WaveformMeter from(44100);
        WaveformMeter to(std::move(from));
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "a moved-from WaveformMeter is spent");
        to.feed(samples);
        check(to.finish().isValid(), "the WaveformMeter moved to measures");
    }
    {
        MixMeter from(44100);
        MixMeter to(std::move(from));
        from.feed(samples);
        check(from.finish({}).error == AnalysisError::AlreadyFinished, "a moved-from MixMeter is spent");
        to.feed(samples);
        check(to.finish({}).error == AnalysisError::TooShort, "the MixMeter moved to measures (and finds no grid)");
    }
    {
        // A cancel moves with the instance: the one moved to is cancelled.
        Analyzer from(44100);
        from.cancel();
        Analyzer to(44100);
        to = std::move(from);
        to.feed(samples);
        const Analysis cancelled = to.finish();
        check(cancelled.grid.error == AnalysisError::Cancelled && cancelled.key.error == AnalysisError::Cancelled
                  && cancelled.waveform.error == AnalysisError::Cancelled,
              "a cancel moves with the Analyzer");
    }
    {
        BeatGridAnalyzer from(44100);
        from.cancel();
        BeatGridAnalyzer to(44100);
        to = std::move(from);
        to.feed(samples);
        check(to.finish().error == AnalysisError::Cancelled, "a cancel moves with the BeatGridAnalyzer");
    }
}

}  // namespace

int main()
{
    const std::vector<float> samples = clicks();
    movedFromIsSpent(samples);
    if (failures == 0) {
        std::printf("The classes keep their binary layout and their move contract.\n");
        return 0;
    }
    std::printf("%d check(s) failed.\n", failures);
    return 1;
}
