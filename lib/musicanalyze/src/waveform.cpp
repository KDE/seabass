// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/waveform.hpp"

#include "cancel.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <optional>
#include <utility>

namespace musicanalyze
{

namespace
{

// A second-order filter in transposed direct form II, coefficients from
// the Audio EQ Cookbook with Q = 1/sqrt(2): a Butterworth low or high
// pass. Doubles throughout: at 150 Hz and 48 kHz the poles sit close to
// the unit circle, where floats lose the low end.
class Biquad
{
public:
    enum class Kind { LowPass, HighPass };

    Biquad(Kind kind, double cornerHz, int sampleRateHz)
    {
        const double w0 = 2.0 * std::numbers::pi * cornerHz / sampleRateHz;
        const double cosW = std::cos(w0);
        // sin(w0) / (2 Q), and 2 Q is sqrt(2).
        const double alpha = std::sin(w0) / std::numbers::sqrt2;
        const double a0 = 1.0 + alpha;
        if (kind == Kind::LowPass) {
            m_b0 = (1.0 - cosW) / 2.0 / a0;
            m_b1 = (1.0 - cosW) / a0;
        } else {
            m_b0 = (1.0 + cosW) / 2.0 / a0;
            m_b1 = -(1.0 + cosW) / a0;
        }
        m_b2 = m_b0;
        m_a1 = -2.0 * cosW / a0;
        m_a2 = (1.0 - alpha) / a0;
    }

    double process(double x)
    {
        const double y = m_b0 * x + m_z1;
        m_z1 = m_b1 * x - m_a1 * y + m_z2;
        m_z2 = m_b2 * x - m_a2 * y;
        return y;
    }

private:
    double m_b0 = 0.0, m_b1 = 0.0, m_b2 = 0.0, m_a1 = 0.0, m_a2 = 0.0;
    double m_z1 = 0.0, m_z2 = 0.0;
};

// A fourth-order Linkwitz-Riley filter: the same Butterworth twice.
class LinkwitzRiley
{
public:
    LinkwitzRiley(Biquad::Kind kind, double cornerHz, int sampleRateHz)
        : m_first(kind, cornerHz, sampleRateHz), m_second(kind, cornerHz, sampleRateHz)
    {
    }

    double process(double x) { return m_second.process(m_first.process(x)); }

private:
    Biquad m_first;
    Biquad m_second;
};

// The whole measurement, fed in pieces: the filters keep their state
// from one piece to the next, so a source read in chunks gives exactly
// what the same samples in one span give.
class Meter
{
public:
    explicit Meter(int sampleRateHz)
        : m_rate(sampleRateHz),
          m_low(Biquad::Kind::LowPass, WaveformLowMidEdgeHz, sampleRateHz),
          m_midHigh(Biquad::Kind::HighPass, WaveformLowMidEdgeHz, sampleRateHz),
          m_midLow(Biquad::Kind::LowPass, WaveformMidHighEdgeHz, sampleRateHz),
          m_high(Biquad::Kind::HighPass, WaveformMidHighEdgeHz, sampleRateHz)
    {
        m_entryEnd = entryStart(1);
    }

    void feed(std::span<const float> samples)
    {
        for (const float sample : samples) {
            const double x = std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
            const double low = m_low.process(x);
            const double mid = m_midLow.process(m_midHigh.process(x));
            const double high = m_high.process(x);
            m_sumSquares[0] += low * low;
            m_sumSquares[1] += mid * mid;
            m_sumSquares[2] += high * high;
            m_peak = std::max(m_peak, std::abs(x));
            ++m_inEntry;
            ++m_total;
            if (m_total == m_entryEnd) {
                closeEntry();
            }
        }
    }

    Waveform finish()
    {
        if (m_inEntry > 0) {
            closeEntry();
        }
        m_result.sampleRateHz = m_rate;
        m_result.sampleCount = m_total;
        return std::move(m_result);
    }

private:
    std::uint64_t entryStart(std::uint64_t entry) const
    {
        return entry * static_cast<std::uint64_t>(m_rate) / WaveformEntriesPerSecond;
    }

    void closeEntry()
    {
        const auto level = [&](double sumSquares) {
            const double rms = std::sqrt(sumSquares / static_cast<double>(m_inEntry));
            return static_cast<float>(std::min(1.0, rms * std::numbers::sqrt2));
        };
        m_result.entries.push_back({level(m_sumSquares[0]), level(m_sumSquares[1]), level(m_sumSquares[2]),
                                    static_cast<float>(std::min(1.0, m_peak))});
        m_sumSquares = {0.0, 0.0, 0.0};
        m_peak = 0.0;
        m_inEntry = 0;
        m_entryEnd = entryStart(m_result.entries.size() + 1);
    }

    int m_rate;
    LinkwitzRiley m_low;
    LinkwitzRiley m_midHigh;
    LinkwitzRiley m_midLow;
    LinkwitzRiley m_high;
    std::array<double, 3> m_sumSquares{0.0, 0.0, 0.0};
    double m_peak = 0.0;
    std::uint64_t m_inEntry = 0;
    std::uint64_t m_total = 0;
    std::uint64_t m_entryEnd = 0;
    Waveform m_result;
};

}  // namespace

std::size_t waveformEntryCount(std::uint64_t sampleCount, int sampleRateHz)
{
    if (sampleRateHz <= 0) {
        return 0;
    }
    const auto rate = static_cast<std::uint64_t>(sampleRateHz);
    return static_cast<std::size_t>((sampleCount * WaveformEntriesPerSecond + rate - 1) / rate);
}

class WaveformMeter::State
{
public:
    explicit State(int sampleRateHz) : rate(sampleRateHz)
    {
        if (isWaveformSampleRateSupported(sampleRateHz)) {
            meter.emplace(sampleRateHz);
        }
    }
    // Empty where the sample rate is too low, or none.
    std::optional<Meter> meter;
    int rate;
    bool any = false;
};

WaveformMeter::WaveformMeter(int sampleRateHz) : m_state(std::make_unique<State>(sampleRateHz)) {}

WaveformMeter::~WaveformMeter() = default;
WaveformMeter::WaveformMeter(WaveformMeter &&other) noexcept
    : m_state(std::move(other.m_state))
    , m_cancelled(other.m_cancelled.load(std::memory_order_relaxed))
{
}
WaveformMeter &WaveformMeter::operator=(WaveformMeter &&other) noexcept
{
    m_state = std::move(other.m_state);
    m_cancelled.store(other.m_cancelled.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
}

void WaveformMeter::cancel() noexcept
{
    m_cancelled.store(true, std::memory_order_relaxed);
}

void WaveformMeter::feed(std::span<const float> samples)
{
    if (m_state && !samples.empty()) {
        m_state->any = true;
        if (m_state->meter) {
            // A block at a time, so a cancel is seen while a whole track
            // handed over is measured; a cancel leaves the meter spent.
            constexpr std::size_t Block = 65536;
            Meter &meter = *m_state->meter;
            const bool done = internal::runUnlessCancelled(m_cancelled, [&] {
                for (std::size_t from = 0; from < samples.size(); from += Block) {
                    internal::checkCancelled();
                    meter.feed(samples.subspan(from, std::min(Block, samples.size() - from)));
                }
            });
            if (!done) {
                m_state.reset();
            }
        }
    }
}

Waveform WaveformMeter::finish()
{
    Waveform waveform;
    if (m_cancelled.load(std::memory_order_relaxed)) {
        waveform.error = AnalysisError::Cancelled;
    } else if (!m_state) {
        waveform.error = AnalysisError::AlreadyFinished;
    } else if (m_state->rate <= 0) {
        waveform.error = AnalysisError::NoSampleRate;
    } else if (!m_state->any) {
        waveform.error = AnalysisError::NoSamples;
    } else if (!m_state->meter) {
        waveform.error = AnalysisError::SampleRateTooLow;
    } else {
        waveform = m_state->meter->finish();
    }
    m_state.reset();
    return waveform;
}

bool Waveform::isValid() const
{
    return error == AnalysisError::None;
}

bool isWaveformSampleRateSupported(int sampleRateHz)
{
    return sampleRateHz >= WaveformLowestSampleRateHz;
}

Waveform measureWaveform(std::span<const float> samples, int sampleRateHz, std::stop_token stop)
{
    WaveformMeter meter(sampleRateHz);
    const std::stop_callback cancelOnStop(stop, [&meter] { meter.cancel(); });
    meter.feed(samples);
    return meter.finish();
}

std::vector<WaveformEntry> reduceWaveform(std::span<const WaveformEntry> entries, std::size_t columns)
{
    std::vector<WaveformEntry> out;
    if (entries.empty() || columns == 0) {
        return out;
    }
    out.reserve(columns);
    const std::size_t n = entries.size();
    for (std::size_t j = 0; j < columns; ++j) {
        const std::size_t from = j * n / columns;
        const std::size_t to = std::max(from + 1, (j + 1) * n / columns);
        double low = 0.0, mid = 0.0, high = 0.0, overall = 0.0;
        for (std::size_t i = from; i < to; ++i) {
            low += entries[i].low;
            mid += entries[i].mid;
            high += entries[i].high;
            overall += entries[i].overall;
        }
        const auto count = static_cast<double>(to - from);
        out.push_back({static_cast<float>(low / count), static_cast<float>(mid / count),
                       static_cast<float>(high / count), static_cast<float>(overall / count)});
    }
    return out;
}

}  // namespace musicanalyze
